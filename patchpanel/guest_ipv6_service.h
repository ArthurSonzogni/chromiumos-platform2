// Copyright 2022 The ChromiumOS Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PATCHPANEL_GUEST_IPV6_SERVICE_H_
#define PATCHPANEL_GUEST_IPV6_SERVICE_H_

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <base/memory/weak_ptr.h>

#include "patchpanel/datapath.h"
#include "patchpanel/shill_client.h"
#include "patchpanel/subprocess_controller.h"

namespace patchpanel {

class GuestIPv6Service {
 public:
  enum class ForwardMethod {
    kMethodUnknown,
    kMethodNDProxy,
    kMethodRAServer,
    // b/187462665, b/187918638: If the physical interface is a cellular
    // modem, the network connection is expected to work as a point to point
    // link where neighbor discovery of the remote gateway is not possible.
    // Therefore injecting RA to let guests treat the host as next hop
    // router is needed if using NDProxy.
    kMethodNDProxyInjectingRA
  };

  GuestIPv6Service(SubprocessControllerInterface* nd_proxy,
                   Datapath* datapath,
                   System* system);
  GuestIPv6Service(const GuestIPv6Service&) = delete;
  GuestIPv6Service& operator=(const GuestIPv6Service&) = delete;
  virtual ~GuestIPv6Service();

  // Starts forwarding from the upstream shill Device |upstream_shill_device| to
  // the downstream interface |ifname_downlink|. |mtu| is the MTU of the
  // upstream. |hop_limit| is the CurHopLimit for the downstream. If |mtu| and
  // |hop_limit| have values, then store them into |forward_record_|. Otherwise,
  // use the value which is previously stored at |forward_record_|. When
  // |downlink_is_tethering| is true, |ifname_downlink| is isolated from
  // downlink-to-downlink NS/NA proxying with other downlinks sharing the same
  // uplink.
  //
  // Note: the MTU and CurHopLimit values are only used when the forwarding
  // method is RA server. If there is no stored value, RA server does not
  // announce them.
  void StartForwarding(const ShillClient::Device& upstream_shill_device,
                       const std::string& ifname_downlink,
                       const std::optional<int>& mtu = std::nullopt,
                       const std::optional<int>& hop_limit = std::nullopt,
                       bool downlink_is_tethering = false);

  void StopForwarding(const ShillClient::Device& upstream_shill_device,
                      const std::string& ifname_downlink);

  virtual void StopUplink(const ShillClient::Device& upstream_shill_device);

  // Start and stop packet filter mode for ARC interfaces which should be
  // applied when ARC is in doze mode. When in packet filter mode, NS and NA are
  // not forwarded to ARC interfaces, and NS responding to known ARC global
  // addresses are offloaded to host kernel instead.
  void StartARCPacketFilter(const std::vector<std::string_view>& arc_ifnames);
  void StopARCPacketFilter();

  virtual void OnUplinkIPv6Changed(
      const ShillClient::Device& upstream_shill_device);

  virtual void UpdateUplinkIPv6DNS(
      const ShillClient::Device& upstream_shill_device);

  // For local hotspot there is no uplink. We need to first start the RA
  // server on the tethering link with the provided prefix info.
  // StartForwarding() is still expected to be called among this link and
  // other downlinks later to propagate this private prefix to those
  // downlinks and to enable NA/NS forwarding.
  void StartLocalHotspot(const std::string& ifname_hotspot_link,
                         const std::string& prefix,
                         const std::vector<std::string>& rdnss,
                         const std::vector<std::string>& dnssl);

  void StopLocalHotspot(const std::string& ifname_hotspot_link);

  // Allow manually set a uplink to use NDProxy or RA server for test
  // purpose. This will be exposed by Manager through dbus for tast.
  void SetForwardMethod(const ShillClient::Device& upstream_shill_device,
                        ForwardMethod method);

  // Notify GuestIPv6Service that a certain (global) IPv6 address |ip| is
  // configured on a certain downstream neighbor, connected through
  // |ifname_downlink|. GuestIPv6Service will add a /128 route to that downlink.
  // Returns true if |ip| was newly registered in |downstream_neighbors_| (even
  // if installing the /128 host route fails), and false if it was already
  // registered, postponed, or rejected.
  bool RegisterDownstreamNeighborIP(const std::string& ifname_downlink,
                                    const net_base::IPv6Address& ip);

  static net_base::IPv6CIDR IPAddressTo64BitPrefix(
      const net_base::IPv6Address& addr_str);

 protected:
  virtual void SendNDProxyControl(
      NDProxyControlMessage::NDProxyRequestType type,
      int32_t if_id_primary,
      int32_t if_id_secondary);

  virtual bool StartRAServer(const std::string& ifname,
                             const net_base::IPv6CIDR& prefix,
                             const std::vector<std::string>& rdnss,
                             const std::optional<int>& mtu,
                             const std::optional<int>& hop_limit);
  virtual bool StopRAServer(const std::string& ifname);

  // Callback from NDProxy telling us to add a new IPv6 route to guest or IPv6
  // address to guest-facing interface.
  void OnNDProxyMessage(const FeedbackMessage& msg);

  // It's protected so that can be accessed in the unit tests.
  bool CreateConfigFile(const std::string& ifname,
                        const net_base::IPv6CIDR& prefix,
                        const std::vector<std::string>& rdnss,
                        const std::optional<int>& mtu,
                        const std::optional<int>& hop_limit);

 private:
  struct ForwardEntry {
    ForwardMethod method;
    std::set<std::string> downstream_ifnames;
    std::set<std::string> tethering_downlinks;
    std::optional<int> mtu;
    std::optional<int> hop_limit;
  };

  // Helper functions to find corresponding uplink interface for a downlink and
  // all downlink interfaces for an uplink.
  std::optional<std::string> DownlinkToUplink(const std::string& downlink);
  const std::set<std::string>& UplinkToDownlinks(const std::string& uplink);

  // Queries |uplink_ips_| without modifying it.
  // Return std::nullopt if |uplink_ips_| doesn't contain |ifname|.
  const std::optional<net_base::IPv6Address> GetUplinkIp(
      const std::string& ifname) const;

  // Returns the downlink interface name where |ip| is currently registered in
  // |downstream_neighbors_|, or std::nullopt if not registered.
  std::optional<std::string> FindDownlinkForNeighborIP(
      const net_base::IPv6Address& ip) const;

  // Removes |ip| from |downstream_neighbors_| across all downlinks along with
  // its /128 host route and any offloaded ARC sleep-mode neighbor proxy.
  // Must be called whenever an uplink acquires or changes its IPv6 address in
  // |uplink_ips_| (in StartForwarding() and OnUplinkIPv6Changed()) to enforce
  // the invariant that no host uplink IPv6 address is ever installed as a
  // downstream /128 host route.
  void PruneDownstreamNeighborIP(const net_base::IPv6Address& ip);

  // Removes the /128 host route for |ip|. If ARC sleep mode is active on
  // |ifname_downlink| and |ifname_uplink| is known, also removes its offloaded
  // neighbor proxy on |ifname_uplink|. Does not modify |downstream_neighbors_|.
  void RemoveNeighborRouteAndProxy(
      const std::optional<std::string>& ifname_uplink,
      const std::string& ifname_downlink,
      const net_base::IPv6Address& ip);

  // Uninstalls all /128 host routes and offloaded ARC sleep-mode neighbor
  // proxies for |ifname_downlink|, removes |ifname_downlink| from
  // |downstream_neighbors_|, and returns the uninstalled neighbor IPs.
  std::set<net_base::IPv6Address> UninstallDownstreamNeighbors(
      const std::string& ifname_uplink, const std::string& ifname_downlink);

  // Tears down and forgets all tracked downstream neighbor state for
  // |ifname_downlink|.
  void ClearDownstreamNeighbors(const std::string& ifname_uplink,
                                const std::string& ifname_downlink);

  // Uninstalls all active downstream neighbors for |ifname_downlink| and moves
  // them to |pending_downstream_neighbors_| (b/304887221) so they can be
  // restored if uplink IPv6 returns soon within the same prefix.
  void MoveDownstreamNeighborsToPending(const std::string& ifname_uplink,
                                        const std::string& ifname_downlink);

  // Re-validates and restores any neighbor IPs saved in
  // |pending_downstream_neighbors_| for |ifname_downlink| (postponed before the
  // uplink acquired IPv6, or retained across a temporary uplink IPv6 loss per
  // b/304887221) via RegisterDownstreamNeighborIP(). If ARC sleep mode is
  // active on |ifname_downlink|, also re-adds the offloaded neighbor proxy on
  // |ifname_uplink| for each newly restored neighbor.
  void RestorePendingDownstreamNeighbors(const std::string& ifname_uplink,
                                         const std::string& ifname_downlink);

  // Get the supposed-to-be forward method of a certain |upstream_device|, based
  // on the override set by SetForwardMethod(), existence of IA_PD, and the
  // upstream technology (in this order).
  GuestIPv6Service::ForwardMethod GetForwardMethod(
      const ShillClient::Device& upstream_device) const;

  // IPv6 neighbor discovery forwarder process handler. Owned by Manager.
  SubprocessControllerInterface* nd_proxy_;
  // Routing and iptables controller service. Owned by Manager.
  Datapath* datapath_;
  // Owned by PatchpanelDaemon.
  System* system_;

  bool StartRadvd(const std::string& ifname);

  // The current forwarding records, keyed by the upstream interface name.
  std::map<std::string /*upstream_ifname*/, ForwardEntry> forward_record_;
  std::map<std::string, ForwardMethod> forward_method_override_;

  // The ifnames for ARC-facing downlinks to which the unrelated NS and NA
  // should be filtered to avoid waking up ARC from sleep. Empty when filter is
  // not enabled.
  std::set<std::string> arc_filter_ifnames_;

  // We cache the if_ids of netdevices when start forwarding to ensure that the
  // same ones are used when stop forwarding. Note that it is possible that the
  // netdevice is already no longer available when we received the StopUplink()
  // call.
  std::map<std::string, int32_t> if_cache_;

  // Uplink ifname -> the primary IPv6 address on that uplink
  // (network_config.ipv6_addresses[0], where shill's SLAACController prefers
  // non-deprecated GUAs over ULAs and deprecated addresses). GuestIPv6Service
  // intentionally supports only a single /64 prefix per uplink derived from
  // this address, matching ShillClient::NotifyIPv6NetworkChangeHandlers().
  std::map<std::string, net_base::IPv6Address> uplink_ips_;
  // Similarly, uplink ifname -> DNS servers information from shill.
  std::map<std::string, std::vector<std::string>> uplink_dns_;

  // The IP addresses of neighbors discovered on each downlink that currently
  // have /128 host routes installed.
  std::map<std::string, std::set<net_base::IPv6Address>> downstream_neighbors_;
  // Neighbor IP addresses discovered on each downlink while its uplink had no
  // IPv6 address (or retained across temporary uplink IPv6 loss per
  // b/304887221). Routes are not installed for these until the uplink gets an
  // IPv6 address.
  std::map<std::string, std::set<net_base::IPv6Address>>
      pending_downstream_neighbors_;

  base::WeakPtrFactory<GuestIPv6Service> weak_factory_{this};
};

}  // namespace patchpanel

#endif  // PATCHPANEL_GUEST_IPV6_SERVICE_H_
