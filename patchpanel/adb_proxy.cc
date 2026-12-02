// Copyright 2019 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "patchpanel/adb_proxy.h"

#include <linux/vm_sockets.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sysexits.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <base/functional/bind.h>
#include <base/logging.h>
#include <base/memory/ptr_util.h>
#include <base/strings/string_number_conversions.h>
#include <base/strings/stringprintf.h>
#include <brillo/key_value_store.h>
#include <chromeos/dbus/service_constants.h>
#include <chromeos/net-base/byte_utils.h>
#include <chromeos/net-base/socket.h>
#include <chromeos/net-base/socket_forwarder.h>
#include <dbus/message.h>
#include <dbus/object_path.h>
#include <dbus/object_proxy.h>

#include "patchpanel/ipc.h"
#include "patchpanel/message_dispatcher.h"
#include "patchpanel/minijailed_process_runner.h"
#include "patchpanel/net_util.h"
#include "patchpanel/patchpanel_daemon.h"
#include "patchpanel/system.h"

namespace patchpanel {
namespace {
constexpr uint32_t kVsockPort = 5555;
constexpr int kMaxConn = 16;
constexpr int kDbusTimeoutMs = 200;
}  // namespace

AdbProxy::AdbProxy(base::ScopedFD control_fd)
    : AdbProxy(std::move(control_fd),
               kAdbProxyTcpListenPort,
               System().IsDevModeEnabled()) {}

AdbProxy::AdbProxy(base::ScopedFD control_fd,
                   uint16_t listen_port,
                   bool dev_mode_enabled)
    : listen_port_(listen_port),
      msg_dispatcher_(std::move(control_fd)),
      arcvm_vsock_cid_(std::nullopt),
      dev_mode_enabled_(dev_mode_enabled) {
  msg_dispatcher_.RegisterFailureHandler(base::BindRepeating(
      &AdbProxy::OnParentProcessExit, weak_factory_.GetWeakPtr()));

  msg_dispatcher_.RegisterMessageHandler(base::BindRepeating(
      &AdbProxy::OnGuestMessage, weak_factory_.GetWeakPtr()));
}

// static
std::unique_ptr<AdbProxy> AdbProxy::CreateForTesting(
    base::ScopedFD control_fd,
    scoped_refptr<dbus::Bus> bus,
    uint16_t listen_port,
    bool dev_mode_enabled) {
  auto proxy = base::WrapUnique(
      new AdbProxy(std::move(control_fd), listen_port, dev_mode_enabled));
  proxy->bus_ = std::move(bus);
  return proxy;
}

AdbProxy::~AdbProxy() = default;

int AdbProxy::OnInit() {
  // Prevent the main process from sending us any signals.
  if (setsid() < 0) {
    PLOG(ERROR) << "Failed to created a new session with setsid; exiting";
    return EX_OSERR;
  }
  EnterChildProcessJail();
  return DBusDaemon::OnInit();
}

void AdbProxy::Reset() {
  src_.reset();
  fwd_.clear();
  arcvm_vsock_cid_ = std::nullopt;
}

void AdbProxy::OnFileCanReadWithoutBlocking() {
  struct sockaddr_storage client_src = {};
  socklen_t sockaddr_len = sizeof(client_src);
  if (std::unique_ptr<net_base::Socket> client_conn =
          src_->Accept((struct sockaddr*)&client_src, &sockaddr_len)) {
    LOG(INFO) << "new adb connection from " << client_src;
    if (std::unique_ptr<net_base::Socket> adbd_conn = Connect()) {
      auto fwd = std::make_unique<net_base::SocketForwarder>(
          base::StringPrintf("adbp%d-%d", client_conn->Get(), adbd_conn->Get()),
          std::move(client_conn), std::move(adbd_conn));
      fwd->Start();
      fwd_.emplace_back(std::move(fwd));
    }
  } else {
    PLOG(ERROR) << "Failed to accept incoming adb connection";
  }

  // Cleanup any defunct forwarders.
  for (auto it = fwd_.begin(); it != fwd_.end();) {
    if (!(*it)->IsRunning() && (*it)->HasBeenStarted()) {
      it = fwd_.erase(it);
    } else {
      ++it;
    }
  }
}

std::unique_ptr<net_base::Socket> AdbProxy::Connect() const {
  if (!arcvm_vsock_cid_.has_value()) {
    LOG(ERROR) << "Undefined ARCVM CID";
    return nullptr;
  }
  struct sockaddr_vm addr_vm = {0};
  addr_vm.svm_family = AF_VSOCK;
  addr_vm.svm_port = kVsockPort;
  addr_vm.svm_cid = arcvm_vsock_cid_.value();
  std::unique_ptr<net_base::Socket> dst =
      net_base::Socket::Create(AF_VSOCK, SOCK_STREAM);
  if (!dst) {
    PLOG(ERROR) << "Failed to create VSOCK socket";
    return nullptr;
  }
  if (dst->Connect((const struct sockaddr*)&addr_vm, sizeof(addr_vm))) {
    LOG(INFO) << "Established adbd connection to " << addr_vm;
    return dst;
  }
  PLOG(ERROR) << "Failed to connect VSOCK socket to adbd at " << addr_vm;
  return nullptr;
}

void AdbProxy::OnParentProcessExit() {
  LOG(ERROR) << "Quitting because the parent process died";
  Reset();
  Quit();
}

void AdbProxy::OnGuestMessage(const SubprocessMessage& root_msg) {
  if (!root_msg.has_control_message()) {
    LOG(ERROR) << "Unexpected message type";
    return;
  }
  if (!root_msg.control_message().has_guest_message()) {
    return;
  }
  const GuestMessage& msg = root_msg.control_message().guest_message();
  if (msg.type() == GuestMessage::UNKNOWN_GUEST) {
    LOG(DFATAL) << "Unexpected message from unknown guest";
    return;
  }

  if (msg.type() == GuestMessage::TERMINA_VM ||
      msg.type() == GuestMessage::BRUSCHETTA_VM) {
    // Re-check ADB sideloading status when a Crostini/Bruschetta VM starts in
    // case ARCVM was already running before sideloading was enabled during the
    // pre-login confirmation screen.
    if (msg.event() == GuestMessage::START && arcvm_vsock_cid_.has_value()) {
      Listen();
    }
    return;
  }

  if (msg.type() != GuestMessage::ARC_VM) {
    return;
  }

  // On ARC down, cull any open connections and stop listening.
  if (msg.event() == GuestMessage::STOP) {
    if (!arcvm_vsock_cid_.has_value()) {
      LOG(WARNING)
          << "Received STOP message for ARC_VM but ARCVM CID was undefined";
      return;
    }
    // The stop message for ARCVM may be sent after a new VM is started. Only
    // stop if the CID matched the latest started ARCVM CID.
    if (msg.arcvm_vsock_cid() != arcvm_vsock_cid_.value()) {
      LOG(WARNING) << "Mismatched ARCVM CIDs " << arcvm_vsock_cid_.value()
                   << " != " << msg.arcvm_vsock_cid();
      return;
    }
    Reset();
    return;
  }

  arcvm_vsock_cid_ = msg.arcvm_vsock_cid();

  // On ARC up, start accepting connections.
  if (msg.event() == GuestMessage::START) {
    Listen();
  }
}

void AdbProxy::Listen() {
  // ADB proxy is already listening.
  if (src_) {
    return;
  }
  // Only start listening on either developer mode or sideloading on.
  if (!dev_mode_enabled_ && !adb_sideloading_enabled_) {
    adb_sideloading_enabled_ = QueryAdbSideloadingStatus();
  }
  if (!dev_mode_enabled_ && !adb_sideloading_enabled_) {
    LOG(INFO) << "Chrome OS is not in developer mode and ADB sideloading is "
                 "not enabled. ADB proxy is not listening";
    return;
  }
  // Listen on IPv4 and IPv6. Listening on AF_INET explicitly is not needed
  // because net.ipv6.bindv6only sysctl is defaulted to 0 and is not
  // explicitly turned on in the codebase.
  std::unique_ptr<net_base::Socket> src =
      net_base::Socket::Create(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK);
  if (!src) {
    PLOG(ERROR) << "Failed to created TCP listening socket";
    return;
  }
  // Need to set this to reuse the port.
  int on = 1;
  if (!src->SetSockOpt(SOL_SOCKET, SO_REUSEADDR,
                       net_base::byte_utils::AsBytes(on))) {
    PLOG(ERROR) << "setsockopt(SO_REUSEADDR) failed";
    return;
  }
  struct sockaddr_in6 addr = {0};
  addr.sin6_family = AF_INET6;
  addr.sin6_port = htons(listen_port_);
  addr.sin6_addr = in6addr_any;
  if (!src->Bind((const struct sockaddr*)&addr, sizeof(addr))) {
    PLOG(ERROR) << "Cannot bind source socket to " << addr;
    return;
  }

  if (!src->Listen(kMaxConn)) {
    PLOG(ERROR) << "Cannot listen on " << addr;
    return;
  }

  src_ = std::move(src);
  src_->SetReadableCallback(base::BindRepeating(
      &AdbProxy::OnFileCanReadWithoutBlocking, base::Unretained(this)));

  // Run the accept loop.
  LOG(INFO) << "Accepting connections on " << addr;
  return;
}

bool AdbProxy::QueryAdbSideloadingStatus() {
  if (!bus_) {
    return false;
  }

  dbus::ObjectProxy* proxy = bus_->GetObjectProxy(
      login_manager::kSessionManagerServiceName,
      dbus::ObjectPath(login_manager::kSessionManagerServicePath));
  dbus::MethodCall method_call(login_manager::kSessionManagerInterface,
                               login_manager::kSessionManagerQueryAdbSideload);
  base::expected<std::unique_ptr<dbus::Response>, dbus::Error> dbus_response =
      proxy->CallMethodAndBlock(&method_call, kDbusTimeoutMs);

  if (!dbus_response.has_value() || !dbus_response.value()) {
    LOG(WARNING) << __func__ << ": Failed to query ADB sideloading status";
    return false;
  }

  dbus::MessageReader reader(dbus_response.value().get());
  bool enabled = false;
  if (!reader.PopBool(&enabled)) {
    LOG(ERROR) << __func__ << ": Failed to parse QueryAdbSideload response";
    return false;
  }
  return enabled;
}

}  // namespace patchpanel
