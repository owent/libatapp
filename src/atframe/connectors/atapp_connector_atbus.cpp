// Copyright 2026 atframework
//
// Created by owent

#include "atframe/connectors/atapp_connector_atbus.h"

#include <string/string_format.h>
#include <algorithm>
#include <gsl/util>
#include <vector>
#include "detail/libatbus_config.h"

#ifdef ATBUS_MACRO_AUDP_V1
#  include <common/string_oprs.h>
#endif

#if defined(ATFRAMEWORK_UTILS_ENABLE_FMTLIB) && ATFRAMEWORK_UTILS_ENABLE_FMTLIB
#  include <fmt/chrono.h>
#endif

#include <detail/libatbus_error.h>

#include <atframe/atapp.h>
#include <atframe/atapp_common_types.h>
#include <atframe/modules/service_discovery_module.h>

LIBATAPP_MACRO_NAMESPACE_BEGIN

namespace {
enum class atbus_connection_handle_flags_t : uint32_t {
  kNone = 0x00,
  // 本节点主动连接的业务目标设置此标志，仅供下游转发的纯代理不设置。
  kActiveConnection = 0x01,
  // 等待获取服务发现信息后再发起连接
  kWaitForDiscoveryToConnect = 0x02,
  // 拓扑信息已经移除，等待超时后需要unbind
  kLostTopology = 0x04,
  // 是否已就绪，如果是代理节点可能没有 atapp_connection_handle 可用, 无法通过下游判定是否就绪
  kReady = 0x08,
  // 本节点或其代理重试耗尽，暂停主动重连，仅为待发消息保留链路。
  kReconnectSuspended = 0x10,

  // 泄露检查的标记位
  kCheckEven = 0x20,
  kCheckOdd = 0x40,
  kCheckUnregistered = 0x80,
  kCheckMask = kCheckEven | kCheckOdd | kCheckUnregistered,

  // 旧代理已解绑，等待新路径就绪。原本直连的目标不设置此标记。
  kWaitForProxy = 0x100,
  // 本端已选定该节点发起直连，可能仍在等待服务发现。仅按拓扑等待转发不设置。
  kDirectConnectRequested = 0x200,
};

inline static bool check_flag(uint32_t flags, atbus_connection_handle_flags_t flag) {
  return (flags & static_cast<uint32_t>(flag)) != 0;
}

inline static void set_flag(uint32_t &flags, atbus_connection_handle_flags_t flag, bool v) {
  flags &= ~static_cast<uint32_t>(atbus_connection_handle_flags_t::kCheckMask);
  if (v) {
    flags |= static_cast<uint32_t>(flag);
  } else {
    flags &= ~static_cast<uint32_t>(flag);
  }
}

static bool check_atbus_endpoint_available(const atbus::node::ptr_t &node, atbus::bus_id_t id) noexcept {
  if (!node) {
    return false;
  }

  if (id == 0) {
    return false;
  }

  atbus::endpoint *ep = node->get_endpoint(id);
  if (ep == nullptr) {
    return false;
  }

  return ep->is_available();
}

static atbus::bus_id_t get_available_next_hop(const atbus::node::ptr_t &node, atbus::bus_id_t target) {
  atbus::endpoint *next_hop = nullptr;
  if (node != nullptr &&
      0 == node->get_peer_channel(target, &atbus::endpoint::get_data_connection, &next_hop, nullptr, nullptr) &&
      next_hop != nullptr && next_hop->is_available()) {
    return next_hop->get_id();
  }
  return 0;
}

static bool should_disconnect_idle_proxy(const atbus::node::ptr_t &node, atbus::bus_id_t bus_id,
                                         atbus::bus_id_t topology_upstream_bus_id) noexcept {
  if (!node || 0 == bus_id) {
    return false;
  }

  const atbus::endpoint *upstream = node->get_upstream_endpoint();
  if (upstream != nullptr && upstream->get_id() == bus_id) {
    return false;
  }

  if (topology_upstream_bus_id == node->get_id()) {
    return false;
  }

  const auto relation = node->get_topology_relation(bus_id, nullptr);
  return relation == atbus::topology_relation_type::kSameUpstreamPeer ||
         relation == atbus::topology_relation_type::kOtherUpstreamPeer ||
         relation == atbus::topology_relation_type::kInvalid;
}

}  // namespace

struct ATFW_UTIL_SYMBOL_LOCAL atapp_connector_atbus::atbus_connection_handle_data {
  atapp_connection_handle::ptr_t app_handle;
  uint32_t flags = 0;
  uint32_t reconnect_retry_times = 0;
  atfw::util::time::time_utility::raw_time_t reconnect_next_timepoint;
  atfw::util::time::time_utility::raw_time_t lost_topology_timeout;

  atbus::bus_id_t current_bus_id = 0;
  atbus::bus_id_t topology_upstream_bus_id = 0;
  atbus::bus_id_t proxy_bus_id = 0;
  std::unordered_set<atbus::bus_id_t> proxy_for_bus_id;

  jiffies_timer_watcher_t timer_handle;
  atfw::util::time::time_utility::raw_time_t pending_timer_timeout;
#if !defined(NDEBUG)
  int32_t last_update_timer_error = 0;
#endif

  bool can_refresh_indirect_proxy() const noexcept {
    return proxy_bus_id != 0 && topology_upstream_bus_id != 0 && proxy_bus_id != topology_upstream_bus_id &&
           !check_flag(flags, atbus_connection_handle_flags_t::kLostTopology);
  }

  bool waiting_for_proxy() const noexcept {
    return check_flag(flags, atbus_connection_handle_flags_t::kWaitForProxy) ||
           (!check_flag(flags, atbus_connection_handle_flags_t::kActiveConnection) && !proxy_for_bus_id.empty());
  }

  // 纯代理已有下游，但尚未就绪，也未启动本轮重连。等待激活期间仍可被动建连。
  bool is_proxy_waiting_for_activation() const noexcept {
    return !check_flag(flags, atbus_connection_handle_flags_t::kActiveConnection) &&
           !check_flag(flags, atbus_connection_handle_flags_t::kReady) && reconnect_retry_times == 0 &&
           !proxy_for_bus_id.empty();
  }

  bool can_reconnect_directly() const noexcept {
    return check_flag(flags, atbus_connection_handle_flags_t::kActiveConnection) ||
           check_flag(flags, atbus_connection_handle_flags_t::kDirectConnectRequested);
  }

  atbus::bus_id_t available_next_hop(const atbus::node::ptr_t &node, const handle_map_t &handles) const {
    const auto id = get_available_next_hop(node, current_bus_id);
    // 总线可能已有更远的可用祖先，但当前选中的代理还在等待服务发现。
    if (id != 0 && id != current_bus_id && proxy_bus_id != 0 && id != proxy_bus_id) {
      auto proxy = handles.find(proxy_bus_id);
      if (proxy != handles.end() && proxy->second &&
          check_flag(proxy->second->flags, atbus_connection_handle_flags_t::kWaitForDiscoveryToConnect)) {
        return 0;
      }
    }
    return id;
  }

  void touch() noexcept { flags &= ~static_cast<uint32_t>(atbus_connection_handle_flags_t::kCheckMask); }
};

LIBATAPP_MACRO_API atapp_connector_atbus::atapp_connector_atbus(app &owner)
    : atapp_connector_impl(owner), last_connect_bus_id_(0), last_connect_result_(0) {
  register_protocol("mem");
  register_protocol("shm");
  register_protocol("unix");
  register_protocol("pipe");
  register_protocol("ipv4");
  register_protocol("ipv6");
  register_protocol("atcp");
#ifdef ATBUS_MACRO_AUDP_V1
  register_protocol("audp");
#endif
  register_protocol("dns");

  atbus_topology_data_ = atfw::util::memory::make_strong_rc<atbus::topology_data>();
}

LIBATAPP_MACRO_API atapp_connector_atbus::~atapp_connector_atbus() { cleanup(); }

LIBATAPP_MACRO_API gsl::string_view atapp_connector_atbus::name() const noexcept { return "atapp::connector.atbus"; }

LIBATAPP_MACRO_API void atapp_connector_atbus::reload() noexcept {
  // checking atbus_topology_data changes
  const protocol::atbus_topology_data &topology_data_conf = get_owner()->get_origin_configure().bus().topology().data();
  bool changed = static_cast<int>(atbus_topology_data_->labels.size()) != topology_data_conf.label_size() ||
                 atbus_topology_data_->hostname != atbus::node::get_hostname() ||
                 atbus_topology_data_->pid != atbus::node::get_pid();
  for (const auto &label : topology_data_conf.label()) {
    if (changed) {
      break;
    }

    auto iter = atbus_topology_data_->labels.find(label.first);
    if (iter == atbus_topology_data_->labels.end()) {
      changed = true;
      break;
    }
    if (iter->second != label.second) {
      changed = true;
      break;
    }
  }

  if (changed) {
    atbus_topology_data_->pid = atbus::node::get_pid();
    atbus_topology_data_->hostname = atbus::node::get_hostname();
    atbus_topology_data_->labels.clear();
    atbus_topology_data_->labels.reserve(static_cast<size_t>(topology_data_conf.label_size()));
    for (const auto &label : topology_data_conf.label()) {
      atbus_topology_data_->labels[label.first] = label.second;
    }

    // etcd update topology data to notify other nodes
    if (get_owner()->get_service_discovery_module()) {
      get_owner()->get_service_discovery_module()->set_maybe_update_keepalive_topology_value();
    }
  }

  // checking atbus_topology_data changes
  const protocol::atbus_topology_rule &topology_rule_conf = get_owner()->get_origin_configure().bus().topology().rule();
  atbus_topology_policy_rule_.require_same_process = topology_rule_conf.require_same_process();
  atbus_topology_policy_rule_.require_same_hostname = topology_rule_conf.require_same_host();
  atbus_topology_policy_rule_.require_label_values.clear();
  atbus_topology_policy_rule_.require_label_values.reserve(static_cast<size_t>(topology_rule_conf.match_label_size()));
  for (const auto &label : topology_rule_conf.match_label()) {
    auto &values = atbus_topology_policy_rule_.require_label_values[label.first];
    values.clear();
    values.reserve(static_cast<size_t>(label.second.value_size()));
    for (const auto &v : label.second.value()) {
      values.insert(v);
    }
  }
}

LIBATAPP_MACRO_API uint32_t
atapp_connector_atbus::get_address_type(const atbus::channel::channel_address_t &addr) const noexcept {
  uint32_t ret = 0;
  if (atbus::channel::is_duplex_address(addr.address)) {
    ret |= static_cast<uint32_t>(address_type_t::kDuplex);
  } else {
    ret |= static_cast<uint32_t>(address_type_t::kSimplex);
  }

  if (atbus::channel::is_local_host_address(addr.address)) {
    ret |= static_cast<uint32_t>(address_type_t::kLocalHost);
  }

  if (atbus::channel::is_local_process_address(addr.address)) {
    ret |= static_cast<uint32_t>(address_type_t::kLocalProcess);
  }

  return ret;
}

LIBATAPP_MACRO_API bool atapp_connector_atbus::check_address_connectable(
    const atbus::channel::channel_address_t &addr, const etcd_discovery_node &discovery) noexcept {
  // 单工地址指能作为数据通道，由atbus内部发起连接，不能作为初始控制通道
  if (atbus::channel::is_simplex_address(addr.address)) {
    return false;
  }

  if (atbus::channel::is_local_process_address(addr.address)) {
    if (discovery.get_discovery_info().pid() != atbus::node::get_pid()) {
      return false;
    }
  }

  if (atbus::channel::is_local_host_address(addr.address)) {
    if (discovery.get_discovery_info().hostname() != atbus::node::get_hostname()) {
      return false;
    }
  }

  return true;
}

LIBATAPP_MACRO_API int32_t atapp_connector_atbus::on_start_listen(const atbus::channel::channel_address_t &addr) {
  atbus::node::ptr_t node = get_owner()->get_bus_node();
  if (!node) {
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }

  return node->listen(addr.address);
}

LIBATAPP_MACRO_API int32_t atapp_connector_atbus::on_start_connect(const etcd_discovery_node &discovery,
                                                                   atapp_endpoint & /*endpoint*/,
                                                                   const atbus::channel::channel_address_t & /*addr*/,
                                                                   const atapp_connection_handle::ptr_t &handle) {
  // 上层会循环查询多个连接，对于atbus来说一次连接就会考虑所有拓扑关系，不需要重复查询
  if (0 != last_connect_bus_id_ && last_connect_bus_id_ == discovery.get_discovery_info().id() && handle != nullptr &&
      last_connect_handle_.lock() == handle) {
    return last_connect_result_;
  }

  int32_t ret = try_connect_to(discovery, handle, true);
  if (ret == EN_ATAPP_ERR_SUCCESS && handle != nullptr && !handle->is_closing()) {
    // 先让新句柄接入自己的上游，再换绑直属下游，避免提前释放两者共用的旧代理。
    refresh_indirect_downstream(handle->get_private_data_u64(), true);
  }
  last_connect_bus_id_ = discovery.get_discovery_info().id();
  last_connect_handle_ = handle;
  last_connect_result_ = ret;
  return ret;
}

LIBATAPP_MACRO_API int32_t atapp_connector_atbus::on_close_connection(atapp_connection_handle &handle) {
  uint64_t target_server_id = handle.get_private_data_u64();
  // remove handle
  handle_map_t::iterator iter = handles_.find(target_server_id);
  if (iter != handles_.end() && iter->second && iter->second->app_handle.get() == &handle) {
    if (!iter->second->proxy_for_bus_id.empty() && !get_owner()->is_closing()) {
      // 业务端点已移除，保留下游依赖的代理链和重试状态。
      set_flag(iter->second->flags, atbus_connection_handle_flags_t::kActiveConnection, false);
      iter->second->app_handle.reset();
      return EN_ATBUS_ERR_SUCCESS;
    }
    remove_connection_handle(iter);
  }

  return EN_ATBUS_ERR_SUCCESS;
}

LIBATAPP_MACRO_API int32_t atapp_connector_atbus::on_send_forward_request(atapp_connection_handle *handle, int32_t type,
                                                                          uint64_t *sequence,
                                                                          gsl::span<const unsigned char> data,
                                                                          const atapp::protocol::atapp_metadata *) {
  if (nullptr == handle) {
    return EN_ATAPP_ERR_NOT_INITED;
  }

  atbus::node::ptr_t node = get_owner()->get_bus_node();
  if (!node) {
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }

  atbus::node::send_data_options_t opts;
  if (sequence != nullptr) {
    opts.sequence = *sequence;
  }
  const auto target_id = handle->get_private_data_u64();
  int32_t ret = node->send_data(target_id, type, data, opts);
  if (sequence != nullptr) {
    *sequence = opts.sequence;
  }

  // 如果连接不可用，则要进入修复流程
  if (EN_ATBUS_ERR_ATNODE_NO_CONNECTION == ret || EN_ATBUS_ERR_ATNODE_INVALID_ID == ret) {
    auto iter = handles_.find(target_id);
    if (iter != handles_.end() && iter->second && iter->second->app_handle.get() == handle) {
      auto target = iter->second;
      set_handle_unready(target);
      // 补发失败的消息已出队，剩余消息不会再触发首次入队通知。只检查代理路径，不重启暂停的重连。
      auto *endpoint = target->app_handle.get() == handle ? handle->get_endpoint() : nullptr;
      if (target->proxy_bus_id != 0 && endpoint != nullptr && endpoint->get_pending_message_count() != 0) {
        refresh_pending_route(*endpoint, std::move(target), false);
      }
    }
  }
  return ret;
}

LIBATAPP_MACRO_API void atapp_connector_atbus::on_receive_forward_response(
    app_id_t direct_source_id, uint64_t app_id, int32_t type, uint64_t msg_sequence, int32_t error_code,
    gsl::span<const unsigned char> data, const atapp::protocol::atapp_metadata *metadata) {
  handle_map_t::iterator iter = handles_.find(app_id);
  if (iter != handles_.end() && iter->second) {
    iter->second->touch();
    auto *app_handle = iter->second->app_handle.get();
    if (app_handle != nullptr && app_handle->get_endpoint() != nullptr) {
      atapp_connector_impl::on_receive_forward_response(direct_source_id, app_handle, type, msg_sequence, error_code,
                                                        data, metadata);
      return;
    }
  }

  // 纯代理没有业务端点，迟到的响应仍需保留总线返回的 app_id。
  app::message_t msg;
  msg.data = data;
  msg.metadata = metadata;
  msg.message_sequence = msg_sequence;
  msg.type = type;

  app::message_sender_t sender;
  sender.direct_source_id = direct_source_id;
  sender.id = app_id;
  sender.remote = get_owner()->get_endpoint(app_id);
  if (nullptr != sender.remote) {
    sender.name = sender.remote->get_name();
  }

  get_owner()->trigger_event_on_forward_response(sender, msg, error_code);
}

LIBATAPP_MACRO_API void atapp_connector_atbus::on_discovery_event(etcd_discovery_action_t action,
                                                                  const etcd_discovery_node::ptr_t &discovery) {
  // clear connect result cache
  last_connect_bus_id_ = 0;
  last_connect_handle_.reset();

  // 服务发现信息上线，且该节点正在等待连接，则发起连接
  if (action == etcd_discovery_action_t::kPut && discovery) {
    resume_handle_discovery(*discovery);
  } else if (discovery) {
    auto iter = handles_.find(discovery->get_discovery_info().id());
    if (iter != handles_.end() && iter->second) {
      // 服务发现信息删除，则标记为waiting_discovery。可能需要设置定时器等待重连
      set_handle_waiting_discovery(iter->second);
    }
  }
}

LIBATAPP_MACRO_API void atapp_connector_atbus::remove_topology_peer(atbus::bus_id_t target_bus_id) {
  // clear connect result cache
  last_connect_bus_id_ = 0;
  last_connect_handle_.reset();

  handle_map_t::iterator iter = handles_.find(target_bus_id);
  if (iter == handles_.end()) {
    return;
  }

  if (!iter->second) {
    remove_connection_handle(iter);
    return;
  }

  set_handle_lost_topology(iter->second);
}

LIBATAPP_MACRO_API void atapp_connector_atbus::update_topology_peer(atbus::bus_id_t target_bus_id,
                                                                    atbus::bus_id_t target_upstream_id,
                                                                    const atbus::topology_data::ptr_t & /*data*/) {
  // clear connect result cache
  last_connect_bus_id_ = 0;
  last_connect_handle_.reset();

  // 当前节点即使已有句柄，也可能被跨级代理跳过。先更新自身，再检查未收到 PUT 的下游。
  auto refresh_downstream =
      gsl::finally([this, target_bus_id]() { refresh_indirect_downstream(target_bus_id, false); });
  handle_map_t::iterator iter = handles_.find(target_bus_id);
  if (iter == handles_.end()) {
    return;
  }

  auto handle = iter->second;
  if (!handle) {
    remove_connection_handle(iter);
    return;
  }
  // DELETE 期间可能错过新首跳的 PUT。恢复同一直属上游也要为等待中的代理重建路径。
  const bool restore_proxy = check_flag(handle->flags, atbus_connection_handle_flags_t::kLostTopology) &&
                             !check_flag(handle->flags, atbus_connection_handle_flags_t::kReady) &&
                             handle->waiting_for_proxy();
  set_flag(handle->flags, atbus_connection_handle_flags_t::kLostTopology, false);
  handle->lost_topology_timeout = std::chrono::system_clock::from_time_t(0);

  // 如果不再需要定时器（非丢失信息也非正在重连），则移除定时器
  if (!need_timer(handle)) {
    remove_timer(handle);
  }

  // 直属上游未变时，代理所在的上游链仍可能变化。直连保持原有重连策略。
  if (handle->topology_upstream_bus_id == target_upstream_id && handle->proxy_bus_id == 0 && !restore_proxy) {
    // 如果在等待服务发现信息，且之前因为缺失拓扑数据而放弃了，那么要立即发起重连
    FWLOGDEBUG("atbus node {:#x} on update topology for {:#x} (upstream: {:#x}) and try to reconnect",
               get_owner()->get_app_id(), target_bus_id, target_upstream_id);
    try_direct_reconnect(handle);
    return;
  }
  FWLOGDEBUG("atbus node {:#x} on update topology for {:#x} (old upstream: {:#x}, new upstream: {:#x})",
             get_owner()->get_app_id(), target_bus_id, handle->topology_upstream_bus_id, target_upstream_id);
  const auto previous_upstream_id = handle->topology_upstream_bus_id;
  handle->topology_upstream_bus_id = target_upstream_id;
  if (!refresh_proxy_route(handle, previous_upstream_id != target_upstream_id) &&
      handle->topology_upstream_bus_id == target_upstream_id) {
    // 换绑被拒绝时保留原来的上游，不能覆盖重入回调中更新的拓扑。
    handle->topology_upstream_bus_id = previous_upstream_id;
  }
}

bool atapp_connector_atbus::is_proxy_ready(atbus::bus_id_t proxy_bus_id) const noexcept {
  auto iter = handles_.find(proxy_bus_id);
  return iter != handles_.end() && iter->second != nullptr &&
         check_flag(iter->second->flags, atbus_connection_handle_flags_t::kReady) &&
         !check_flag(iter->second->flags, atbus_connection_handle_flags_t::kReconnectSuspended);
}

void atapp_connector_atbus::refresh_indirect_downstream(atbus::bus_id_t upstream_id, bool rebind_children) {
  if (handles_.empty() || get_owner()->is_closing()) {
    return;
  }
  auto peer = get_owner()->get_topology_peer(upstream_id);
  if (!peer) {
    return;
  }

  // 新句柄只接管直属下游。PUT 时，已就绪或已由当前节点代理的句柄无需换绑。
  auto needs_refresh = [upstream_id, rebind_children](const atbus_connection_handle_data &handle) {
    if (rebind_children) {
      return handle.topology_upstream_bus_id == upstream_id && handle.can_refresh_indirect_proxy();
    }
    if (handle.proxy_bus_id == upstream_id || check_flag(handle.flags, atbus_connection_handle_flags_t::kReady)) {
      return false;
    }
    if (handle.proxy_bus_id == 0) {
      // 新首跳的 PUT 可能晚于旧代理解绑，也可能晚于为下游临时创建纯代理。
      return !check_flag(handle.flags, atbus_connection_handle_flags_t::kLostTopology) && handle.waiting_for_proxy();
    }
    return handle.can_refresh_indirect_proxy();
  };

  std::vector<atbus::topology_peer::ptr_t> pending_peers;
  std::vector<atbus_connection_handle_ptr_t> downstream;
  atbus::bus_id_t shared_hop_id = 0;
  bool check_shared_hop = !rebind_children;
  for (;;) {
    size_t downstream_size = 0;
    peer->foreach_downstream([&downstream_size](const atbus::topology_peer::ptr_t &child) {
      ++downstream_size;
      return true;
    });
    pending_peers.reserve(downstream_size);
    downstream.reserve(downstream_size);
    peer->foreach_downstream([&](const atbus::topology_peer::ptr_t &child) {
      // 拓扑下游可能绕过这个句柄，仍需检查这些分支。
      if (!rebind_children) {
        pending_peers.push_back(child);
      }
      auto iter = handles_.find(child->get_bus_id());
      if (iter == handles_.end() || !iter->second || iter->second->topology_upstream_bus_id != peer->get_bus_id() ||
          !needs_refresh(*iter->second)) {
        return true;
      }

      // 间接下游和它的非直连后代共用同一个拓扑首跳。找到首个候选时才查询一次。
      if (check_shared_hop) {
        check_shared_hop = false;
        atbus::topology_peer::ptr_t first_hop;
        const auto relation = get_owner()->get_topology_relation(upstream_id, &first_hop);
        if (first_hop && (relation == atbus::topology_relation_type::kImmediateDownstream ||
                          relation == atbus::topology_relation_type::kTransitiveDownstream)) {
          shared_hop_id = first_hop->get_bus_id();
        }
      }
      // 首跳变化或已有可用直连时才需要刷新。缺少首跳且没有代理的句柄继续等待拓扑。
      if (iter->second->proxy_bus_id != shared_hop_id ||
          (shared_hop_id != 0 && check_atbus_endpoint_available(get_owner()->get_bus_node(), child->get_bus_id()))) {
        downstream.push_back(iter->second);
      }
      return true;
    });
    if (pending_peers.empty()) {
      break;
    }
    peer = std::move(pending_peers.back());
    pending_peers.pop_back();
  }

  // 换绑可能断开旧代理并同步更新其他候选。结束拓扑遍历后，再按当前绑定和就绪状态处理。
  for (const auto &handle : downstream) {
    if (!needs_refresh(*handle)) {
      continue;
    }
    if (handle->proxy_bus_id == 0) {
      // 之前的换绑可能已同步移除该句柄，不能让旧句柄重新挂入下游集合。
      auto iter = handles_.find(handle->current_bus_id);
      if (iter != handles_.end() && iter->second == handle) {
        refresh_proxy_route(handle, false);
      }
      continue;
    }
    if (rebind_children) {
      refresh_proxy_route(handle, false);
      continue;
    }
    if (is_proxy_ready(handle->proxy_bus_id)) {
      continue;
    }
    const auto next_hop = get_available_next_hop(get_owner()->get_bus_node(), handle->current_bus_id);
    // 暂停期间也要跟随已知的拓扑首跳，才能在它被动建连时唤醒队列。
    if (next_hop != handle->proxy_bus_id &&
        (next_hop != 0 || shared_hop_id != 0 ||
         !check_flag(handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended))) {
      refresh_proxy_route(handle, false);
    }
  }
}

// 只根据已有拓扑重算连接路径。返回 false 表示新上游被拒绝，原代理链未切换。
bool atapp_connector_atbus::refresh_proxy_route(const atbus_connection_handle_ptr_t &handle, bool upstream_changed) {
  const auto target_bus_id = handle->current_bus_id;
  const auto target_upstream_id = handle->topology_upstream_bus_id;
  // 已绑定直属上游时直接保留原链路，无需再查句柄。
  auto upstream_iter = target_upstream_id == 0 || handle->proxy_bus_id == target_upstream_id
                           ? handles_.end()
                           : handles_.find(target_upstream_id);
  if (handle->proxy_bus_id != 0) {
    const auto &node = get_owner()->get_bus_node();
    bool keep_proxy = handle->proxy_bus_id == target_upstream_id || (target_upstream_id == 0 && !upstream_changed);
    // 已有直属上游时保留这一层，才能在它迁移时一起更新。否则可继续复用上游代理。
    if (!keep_proxy && upstream_iter == handles_.end() && target_upstream_id != 0 && node) {
      for (auto peer = node->get_topology_registry()->get_peer(target_upstream_id); peer; peer = peer->get_upstream()) {
        if (peer->get_bus_id() == handle->proxy_bus_id) {
          keep_proxy = true;
          break;
        }
      }
    }
    if (keep_proxy) {
      // DELETE 后恢复相同的链路时，物理连接可能一直可用，不会再有连接就绪事件。
      if (!check_flag(handle->flags, atbus_connection_handle_flags_t::kReady) &&
          handle->available_next_hop(node, handles_) != 0) {
        set_handle_ready(handle);
      }
      return true;
    }
  }

  if (!need_keep_handle(*handle)) {
    release_idle_proxy(handle);
    return true;
  }

  // 快速绑定先检查新路径，乱序的拓扑更新不能破坏原来的代理链。
  const bool direct = check_atbus_endpoint_available(get_owner()->get_bus_node(), target_bus_id);
  if (!direct && upstream_iter != handles_.end() && upstream_iter->second) {
    auto upstream = upstream_iter->second;
    if (!bind_connection_handle_proxy(handle, *upstream)) {
      return false;
    }

    // 只验证了当前目标的下一跳，不能通过共享代理唤醒其他分支。
    const auto next_hop = get_available_next_hop(get_owner()->get_bus_node(), target_bus_id);
    if (next_hop == target_upstream_id ||
        (next_hop != 0 && check_flag(upstream->flags, atbus_connection_handle_flags_t::kReady))) {
      set_handle_ready(handle, upstream_changed);
    } else if (!handle->is_proxy_waiting_for_activation()) {
      set_handle_unready(handle);
      // 已有待发消息的下游不会再次触发首次入队通知，换绑时就要激活新代理。
      if (upstream->is_proxy_waiting_for_activation() &&
          !check_flag(handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended)) {
        ensure_reconnect_timer(upstream);
      }
    }
    return true;
  }

  // 纯代理或等待恢复代理的句柄可能缺少服务发现记录。间接上下游换绑只需要拓扑首跳。
  if (!direct && (handle->waiting_for_proxy() ||
                  check_flag(handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended))) {
    atbus::topology_peer::ptr_t next_hop;
    const auto relation = get_owner()->get_topology_relation(target_bus_id, &next_hop);
    if (next_hop && (relation == atbus::topology_relation_type::kTransitiveUpstream ||
                     relation == atbus::topology_relation_type::kTransitiveDownstream)) {
      return bind_topology_peer(handle, next_hop->get_bus_id());
    }
  }

  // 重算时可能复用旧代理的上游，等新路径确定后再回收。
  auto old_proxy = unbind_connection_handle_proxy(*handle);
  auto cleanup_proxy = gsl::finally([this, &old_proxy]() { release_idle_proxy(old_proxy); });
  if (direct) {
    // 物理连接可能比拓扑 PUT 更早就绪，此时下游才有可用路由。
    set_handle_ready(handle, true);
    return true;
  }
  // 拓扑变化不能让仅等待转发的纯代理开始拨号。
  if (!handle->can_reconnect_directly()) {
    if (check_flag(handle->flags, atbus_connection_handle_flags_t::kReady)) {
      set_handle_unready(handle);
    }
    return true;
  }

  if (old_proxy) {
    // 直连尝试不能复用旧代理的就绪状态。只更新当前句柄，由后续建连流程通知下游。
    set_flag(handle->flags, atbus_connection_handle_flags_t::kWaitForProxy, true);
    set_flag(handle->flags, atbus_connection_handle_flags_t::kReady, false);
    if (handle->app_handle) {
      handle->app_handle->set_unready();
    }
  }

  // 正在等待服务发现信息，跳过
  if (check_flag(handle->flags, atbus_connection_handle_flags_t::kWaitForDiscoveryToConnect)) {
    set_handle_unready(handle);
    return true;
  }
  auto discovery_info = get_owner()->get_discovery_node_by_id(target_bus_id);
  if (!discovery_info && handle->app_handle != nullptr) {
    // 直接传入 send_message 的 discovery 不一定在全局服务发现中。
    auto *endpoint = handle->app_handle->get_endpoint();
    if (endpoint != nullptr) {
      discovery_info = endpoint->get_discovery();
    }
  }
  if (!discovery_info) {
    set_handle_waiting_discovery(handle);
    set_handle_unready(handle);
    return true;
  }

  // 重算链路,仅主动连接的目标允许尝试代理连接
  const bool active = check_flag(handle->flags, atbus_connection_handle_flags_t::kActiveConnection);
  const int32_t result = try_connect_to(*discovery_info, handle->app_handle, active);
  if (active && EN_ATAPP_ERR_NO_AVAILABLE_ADDRESS == result && 0 != target_upstream_id &&
      target_upstream_id != get_owner()->get_app_id() && target_upstream_id != target_bus_id &&
      0 == handle->proxy_bus_id) {
    // 拓扑可能先于总线连接到达。先挂到新上游，连接可用时由它唤醒下游，等待期间仍由目标定时器清理。
    set_handle_unready(handle);
    auto upstream = mutable_connection_handle(target_upstream_id, nullptr);
    if (!try_bind_connection_handle_proxy(handle, upstream)) {
      return true;
    }
    ensure_reconnect_timer(upstream);
  }

  ensure_reconnect_timer(handle);
  return true;
}

LIBATAPP_MACRO_API const atbus::topology_policy_rule &atapp_connector_atbus::get_topology_policy_rule() const noexcept {
  return atbus_topology_policy_rule_;
}

#if !defined(NDEBUG)
LIBATAPP_MACRO_API atbus::bus_id_t atapp_connector_atbus::test_get_connection_handle_proxy_bus_id(
    atbus::bus_id_t target_bus_id) const noexcept {
  auto iter = handles_.find(target_bus_id);
  if (iter == handles_.end() || !iter->second) {
    return 0;
  }
  return iter->second->proxy_bus_id;
}

LIBATAPP_MACRO_API bool atapp_connector_atbus::test_has_connection_handle(
    atbus::bus_id_t target_bus_id) const noexcept {
  return handles_.find(target_bus_id) != handles_.end();
}

LIBATAPP_MACRO_API bool atapp_connector_atbus::test_is_connection_handle_ready(
    atbus::bus_id_t target_bus_id) const noexcept {
  auto iter = handles_.find(target_bus_id);
  if (iter == handles_.end() || !iter->second) {
    return false;
  }
  return check_flag(iter->second->flags, atbus_connection_handle_flags_t::kReady);
}

LIBATAPP_MACRO_API bool atapp_connector_atbus::test_has_lost_topology_flag(
    atbus::bus_id_t target_bus_id) const noexcept {
  auto iter = handles_.find(target_bus_id);
  if (iter == handles_.end() || !iter->second) {
    return false;
  }
  return check_flag(iter->second->flags, atbus_connection_handle_flags_t::kLostTopology);
}

LIBATAPP_MACRO_API uint32_t
atapp_connector_atbus::test_get_connection_handle_reconnect_retry_times(atbus::bus_id_t target_bus_id) const noexcept {
  auto iter = handles_.find(target_bus_id);
  if (iter == handles_.end() || !iter->second) {
    return 0;
  }
  return iter->second->reconnect_retry_times;
}

LIBATAPP_MACRO_API void atapp_connector_atbus::test_set_handle_ready_by_bus_id(atbus::bus_id_t target_bus_id) {
  auto iter = handles_.find(target_bus_id);
  if (iter != handles_.end() && iter->second) {
    set_handle_ready(iter->second);
  }
}

LIBATAPP_MACRO_API void atapp_connector_atbus::test_set_handle_unready_by_bus_id(atbus::bus_id_t target_bus_id) {
  auto iter = handles_.find(target_bus_id);
  if (iter != handles_.end() && iter->second) {
    set_handle_unready(iter->second);
  }
}

LIBATAPP_MACRO_API atapp_connector_atbus::test_connection_handle_debug_info
atapp_connector_atbus::test_get_connection_handle_debug_info(atbus::bus_id_t target_bus_id) const noexcept {
  test_connection_handle_debug_info info;
  auto iter = handles_.find(target_bus_id);
  if (iter == handles_.end() || !iter->second) {
    return info;
  }
  info.exists = true;
  info.flags = iter->second->flags;
  info.reconnect_retry_times = iter->second->reconnect_retry_times;
  info.pending_timer_timeout = iter->second->pending_timer_timeout;
  info.lost_topology_timeout = iter->second->lost_topology_timeout;
  info.reconnect_next_timepoint = iter->second->reconnect_next_timepoint;
  info.timer_handle = iter->second->timer_handle;
  info.proxy_bus_id = iter->second->proxy_bus_id;
  info.proxy_for_count = iter->second->proxy_for_bus_id.size();
  info.last_update_timer_error = iter->second->last_update_timer_error;
  return info;
}
#endif

atfw::util::nostd::nonnull<atapp_connector_atbus::atbus_connection_handle_ptr_t>
atapp_connector_atbus::create_connection_handle(atbus::bus_id_t bus_id, atbus::bus_id_t topology_upstream_bus_id,
                                                const atapp_connection_handle::ptr_t &handle) {
  auto data = atfw::util::memory::make_strong_rc<atapp_connector_atbus::atbus_connection_handle_data>();
  data->app_handle = handle;
  data->flags = static_cast<uint32_t>(handle ? atbus_connection_handle_flags_t::kActiveConnection
                                             : atbus_connection_handle_flags_t::kNone);
  data->reconnect_retry_times = 0;
  data->reconnect_next_timepoint = std::chrono::system_clock::from_time_t(0);
  data->lost_topology_timeout = std::chrono::system_clock::from_time_t(0);
  data->current_bus_id = bus_id;
  data->topology_upstream_bus_id = topology_upstream_bus_id;
  data->proxy_bus_id = 0;

  data->pending_timer_timeout = std::chrono::system_clock::from_time_t(0);
  return data;
}

atfw::util::nostd::nonnull<atapp_connector_atbus::atbus_connection_handle_ptr_t>
atapp_connector_atbus::mutable_connection_handle(atbus::bus_id_t bus_id, const atapp_connection_handle::ptr_t &handle) {
  if (handle) {
    handle->set_private_data_u64(bus_id);
  }
  auto iter = handles_.find(bus_id);
  if (iter != handles_.end() && iter->second) {
    auto data = iter->second;
    data->touch();
    if (handle && data->app_handle != handle) {
      // 纯代理提升为主动连接。替换句柄和后续拨号都可能同步触发回调。
      set_flag(data->flags, atbus_connection_handle_flags_t::kActiveConnection, true);
      data->app_handle = handle;
      if (check_flag(data->flags, atbus_connection_handle_flags_t::kReady)) {
        handle->set_ready();
      } else {
        handle->set_unready();
      }
    }
    return data;
  }

  auto node = get_owner()->get_bus_node();
  atbus::topology_peer::ptr_t topology_peer;
  // 如果没有拓扑信息，需要设置总超时定时器
  if (node) {
    auto registry = node->get_topology_registry();
    if (registry) {
      topology_peer = registry->get_peer(bus_id);
    }
  }
  atbus::bus_id_t topology_upstream_bus_id = 0;
  if (topology_peer && topology_peer->get_upstream() != 0) {
    topology_upstream_bus_id = topology_peer->get_upstream()->get_bus_id();
  }

  atbus_connection_handle_ptr_t ret = create_connection_handle(bus_id, topology_upstream_bus_id, handle);
  // 纯代理可能在物理连接就绪后才创建，此时还没有下游需要唤醒。
  if (!handle && check_atbus_endpoint_available(node, bus_id)) {
    set_flag(ret->flags, atbus_connection_handle_flags_t::kReady, true);
  }
  handles_[bus_id] = ret;

  if (!topology_peer) {
    set_handle_lost_topology(ret);
  }
  return ret;
}

bool atapp_connector_atbus::check_handle_leak(const atbus_connection_handle_ptr_t &handle, bool odd) {
  if (!handle) {
    return false;
  }
  using flag_t = atbus_connection_handle_flags_t;
  auto *ep = handle->app_handle ? handle->app_handle->get_endpoint() : nullptr;
  const bool was_unregistered = check_flag(handle->flags, flag_t::kCheckUnregistered);
  const bool marked = check_flag(handle->flags, odd ? flag_t::kCheckEven : flag_t::kCheckOdd) &&
                      (!ep || (ep->flags_ & atapp_endpoint::kCheckHandle) != 0);
  handle->touch();
  if (ep) {
    ep->flags_ &= ~atapp_endpoint::kCheckHandle;
  }
  // 补定时器不会修改句柄索引，按原期限就地修复。
  const bool has_timer = !handle->timer_handle.expired();
  if (!has_timer && check_flag(handle->flags, flag_t::kLostTopology)) {
    auto timeout = handle->lost_topology_timeout;
    if (handle->reconnect_next_timepoint != std::chrono::system_clock::from_time_t(0)) {
      timeout = (std::min)(timeout, handle->reconnect_next_timepoint);
    }
    update_timer(handle, timeout);
    return false;
  }
  if (!handle->proxy_for_bus_id.empty() || (ep && (ep->is_busy() || ep->get_pending_message_count() != 0))) {
    return false;
  }

  // 仅检查当前句柄实际绑定的端点。两轮都缺少注册和拓扑时，即使 Ready 也要回收。
  const auto id = handle->current_bus_id;
  const bool unregistered =
      ep && ep->get_id() == id && !get_owner()->get_topology_peer(id) && !get_owner()->get_discovery_node_by_id(id);
  if (unregistered) {
    handle->flags |= static_cast<uint32_t>(flag_t::kCheckUnregistered);
  } else if (has_timer) {
    if (need_timer(handle)) {
      return false;
    }
  } else {
    const bool active = check_flag(handle->flags, flag_t::kActiveConnection);
    const bool ready =
        check_flag(handle->flags, flag_t::kReady) || (handle->app_handle && handle->app_handle->is_ready());
    const auto now = app::get_sys_now();
    if ((active && ready) || handle->reconnect_next_timepoint > now || handle->lost_topology_timeout > now) {
      return false;
    }
  }
  const auto current = odd ? flag_t::kCheckOdd : flag_t::kCheckEven;
  handle->flags |= static_cast<uint32_t>(current);
  if (ep) {
    ep->flags_ |= atapp_endpoint::kCheckHandle;
  }
  return marked && (was_unregistered == unregistered);
}

void atapp_connector_atbus::release_leaked_handle(atbus_connection_handle_ptr_t handle) {
  using flag_t = atbus_connection_handle_flags_t;
  const auto id = handle->current_bus_id;
  const bool unregistered = check_flag(handle->flags, flag_t::kCheckUnregistered);
  const bool timer = !handle->timer_handle.expired();
  auto *ep = handle->app_handle ? handle->app_handle->get_endpoint() : nullptr;
  FWLOGWARNING("atapp {:#x} release leaked atbus {} {:#x}({}), flags={:#x}, retries={}, timer={:%F %T}, proxy={:#x}",
               get_owner()->get_app_id(), unregistered ? "endpoint" : (timer ? "timer" : "handle"), id,
               ep ? ep->get_name() : "", handle->flags, handle->reconnect_retry_times, handle->pending_timer_timeout,
               handle->proxy_bus_id);
  if (!check_flag(handle->flags, flag_t::kCheckMask) ||
      (ep != nullptr && (ep->flags_ & atapp_endpoint::kCheckHandle) == 0)) {
    return;
  }
  if (unregistered && ep != nullptr) {
    // 同一端点还可能绑定其他连接器，只移除本次确认失效的连接。
    if (ep->refer_connections_.size() == 1) {
      get_owner()->remove_endpoint(ep->watcher_.lock());
    } else {
      remove_connection_handle(handle);
    }
  } else if (timer) {
    remove_timer(handle);
  } else {
    remove_connection_handle(handle);
  }
}

bool atapp_connector_atbus::has_downstream(const atapp_endpoint &endpoint) const noexcept {
  auto iter = handles_.find(endpoint.get_id());
  return iter != handles_.end() && iter->second && iter->second->app_handle &&
         iter->second->app_handle->get_endpoint() == &endpoint && !iter->second->proxy_for_bus_id.empty();
}

bool atapp_connector_atbus::need_keep_handle(const atbus_connection_handle_data &handle_data) noexcept {
  if (!handle_data.proxy_for_bus_id.empty()) {
    return true;
  }
  if (check_flag(handle_data.flags, atbus_connection_handle_flags_t::kReconnectSuspended)) {
    auto *endpoint = handle_data.app_handle ? handle_data.app_handle->get_endpoint() : nullptr;
    return nullptr != endpoint && endpoint->get_pending_message_count() > 0;
  }
  return check_flag(handle_data.flags, atbus_connection_handle_flags_t::kActiveConnection);
}

int atapp_connector_atbus::on_update_endpoint(const atbus::node & /*n*/, const atbus::endpoint *ep, int res) {
  if (ep == nullptr) {
    return res;
  }

  auto iter = handles_.find(ep->get_id());
  // Maybe destroyed
  if (iter == handles_.end()) {
    return res;
  }

  if (!iter->second) {
    remove_connection_handle(iter);
    return res;
  }

  // 连接失败直接忽略即可，定时器互触发重试和超时删除
  if (res < 0) {
    return res;
  }

  // 如果没有可用的数据连接，则不处理继续等待
  if (!ep->is_available()) {
    return res;
  }

  auto handle = iter->second;
  set_handle_ready(handle);
  return res;
}

void atapp_connector_atbus::stop_reconnect(atbus_connection_handle_ptr_t handle) {
  set_flag(handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended, true);
  bool wait_for_bind = false;
  if (handle->app_handle) {
    auto *endpoint = handle->app_handle->get_endpoint();
    if (nullptr == endpoint && !handle->app_handle->is_closing()) {
      // on_start_connect 返回后才绑定端点，等首次入队或端点已有的首次唤醒再检查队列。
      endpoint = get_owner()->get_endpoint(handle->current_bus_id);
      wait_for_bind = nullptr != endpoint;
    }
    if (endpoint != nullptr) {
      endpoint->request_pending_message_notification();
    }
  }
  handle->reconnect_next_timepoint = std::chrono::system_clock::from_time_t(0);
  remove_timer(handle);
  // 拓扑失效的清理期限独立于重连和消息超时。
  if (check_flag(handle->flags, atbus_connection_handle_flags_t::kLostTopology)) {
    update_timer(handle, handle->lost_topology_timeout);
  }

  // 从叶子开始清理。最后一个下游解绑时也可能回收当前代理。
  const auto downstream_ids = handle->proxy_for_bus_id;
  for (auto id : downstream_ids) {
    auto child = handles_.find(id);
    if (child != handles_.end() && child->second && child->second->proxy_bus_id == handle->current_bus_id) {
      stop_reconnect(child->second);
    }
  }
  if (!wait_for_bind) {
    release_idle_proxy(handle);
  }
}

LIBATAPP_MACRO_API void atapp_connector_atbus::on_pending_messages_changed(atapp_endpoint &endpoint) {
  auto iter = handles_.find(endpoint.get_id());
  auto target = iter == handles_.end() ? nullptr : iter->second;
  if (target == nullptr || target->app_handle == nullptr || target->app_handle->get_endpoint() != &endpoint) {
    return;
  }

  if (0 == endpoint.get_pending_message_count()) {
    release_idle_proxy(target);
    return;
  }
  refresh_pending_route(endpoint, std::move(target), true);
}

void atapp_connector_atbus::refresh_pending_route(atapp_endpoint &endpoint, atbus_connection_handle_ptr_t target,
                                                  bool resume_suspended) {
  if (get_owner()->is_closing() || check_flag(target->flags, atbus_connection_handle_flags_t::kReady)) {
    return;
  }

  auto find_handle = [this](atbus::bus_id_t id) -> atbus_connection_handle_ptr_t {
    auto iter = handles_.find(id);
    return iter == handles_.end() ? nullptr : iter->second;
  };
  // 新消息只恢复这条路径上已暂停的重连，不打断正在退避的共享代理。
  atbus_connection_handle_ptr_t restart;
  atbus::bus_id_t ready_bus_id = 0;
  for (auto current = target; current != nullptr; current = find_handle(current->proxy_bus_id)) {
    auto &hop = *current;
    const bool suspended = check_flag(hop.flags, atbus_connection_handle_flags_t::kReconnectSuspended);
    if (suspended && !restart) {
      if (!resume_suspended) {
        return;
      }
      // 总线路由和代理链可能异步更新，按目标消息实际使用的下一跳恢复。
      ready_bus_id = target->available_next_hop(get_owner()->get_bus_node(), handles_);
      // 直连目标仍需重拨，不能仅因总线可经上游转发就改走代理。
      if (0 == target->proxy_bus_id && ready_bus_id != target->current_bus_id) {
        ready_bus_id = 0;
      }
    }

    // 首次入队或补发失败后沿代理链检查路由，保留各级已有的退避期限。
    const bool check_upstream = !suspended && !restart;
    if (check_upstream && 0 != hop.proxy_bus_id && hop.proxy_bus_id == hop.topology_upstream_bus_id) {
      continue;
    }
    // 跨级代理可能跳过已迁移的节点。即使旧代理在线，新路径也可能尚未连通。
    if (hop.can_refresh_indirect_proxy() &&
        (0 == ready_bus_id ||
         (current == target && ready_bus_id != hop.proxy_bus_id && !is_proxy_ready(hop.proxy_bus_id)))) {
      const auto previous_proxy_id = hop.proxy_bus_id;
      const bool refreshed = refresh_proxy_route(current, false);
      if (target->app_handle == nullptr || target->app_handle->get_endpoint() != &endpoint ||
          check_flag(target->flags, atbus_connection_handle_flags_t::kReady)) {
        return;
      }
      // 当前跨级代理仍是合法祖先，但它自己的上游可能已经迁移。
      if (check_upstream && refreshed && hop.proxy_bus_id == previous_proxy_id) {
        continue;
      }
      // 仍暂停时沿新的代理链重启。
      if (!suspended || !check_flag(hop.flags, atbus_connection_handle_flags_t::kReconnectSuspended)) {
        return;
      }
    }

    if (0 != ready_bus_id) {
      if (hop.current_bus_id == ready_bus_id) {
        set_handle_ready(current);
        // 已就绪的代理不会再次向下传播，直接唤醒它下面暂停的分支。
        if (restart && !check_flag(restart->flags, atbus_connection_handle_flags_t::kReady)) {
          set_handle_ready(restart);
        }
        return;
      }
      if (0 == hop.proxy_bus_id) {
        // 保留仍与拓扑一致的暂停链路，后续上游换绑时才能收到对应的更新。
        auto peer = get_owner()->get_bus_node()->get_topology_registry()->get_peer(target->current_bus_id);
        while (peer && peer->get_upstream() && peer->get_upstream()->get_bus_id() == target->proxy_bus_id) {
          auto parent = find_handle(target->proxy_bus_id);
          if (parent == nullptr || !check_flag(parent->flags, atbus_connection_handle_flags_t::kReconnectSuspended)) {
            break;
          }
          target = parent;
          peer = peer->get_upstream();
        }
        auto proxy = mutable_connection_handle(ready_bus_id, nullptr);
        if (try_bind_connection_handle_proxy(target, proxy)) {
          // 仅切换发送路径。直属上游由拓扑通知更新。
          set_handle_ready(target);
        }
        return;
      }
      if (suspended) {
        restart = current;
      }
      continue;
    }
    if (suspended) {
      set_flag(hop.flags, atbus_connection_handle_flags_t::kReconnectSuspended, false);
      hop.reconnect_retry_times = 0;
      restart = current;
      if (!setup_reconnect_timer(restart, hop.lost_topology_timeout)) {
        return;
      }
    }
    if (current != target && hop.proxy_bus_id == 0 && hop.topology_upstream_bus_id != get_owner()->get_app_id() &&
        !check_flag(target->flags, atbus_connection_handle_flags_t::kLostTopology)) {
      // 被动连接断开后，新消息从业务目标重新选路，不能沿代理链逐级拨号。
      const bool select_peer = resume_suspended && target->proxy_bus_id == hop.current_bus_id &&
                               !hop.can_reconnect_directly() &&
                               !check_flag(hop.flags, atbus_connection_handle_flags_t::kReady) &&
                               !check_flag(hop.flags, atbus_connection_handle_flags_t::kLostTopology);
      if (check_upstream || select_peer) {
        atbus::topology_peer::ptr_t first_hop;
        const auto relation = get_owner()->get_topology_relation(endpoint.get_id(), &first_hop);
        if (check_upstream && relation == atbus::topology_relation_type::kTransitiveDownstream && first_hop &&
            first_hop->get_bus_id() != hop.current_bus_id) {
          // 只换绑发送失败的目标，保留代理自己的直连状态。
          bind_topology_peer(target, first_hop->get_bus_id());
        } else if (select_peer && (relation == atbus::topology_relation_type::kSameUpstreamPeer ||
                                   relation == atbus::topology_relation_type::kOtherUpstreamPeer)) {
          auto discovery = endpoint.get_discovery();
          if (discovery) {
            try_connect_to(*discovery, target->app_handle, true);
          }
          return;
        }
      }
    }
    if (!suspended && hop.reconnect_retry_times > 0) {
      return;
    } else if (restart && hop.is_proxy_waiting_for_activation()) {
      // 新代理只计等待超时，不能因下游恢复而向更上游发起连接。
      ensure_reconnect_timer(current);
      return;
    }
    if (0 == hop.proxy_bus_id) {
      break;
    }
  }
  if (restart) {
    try_direct_reconnect(restart, true);
  }
}

int atapp_connector_atbus::on_add_endpoint(const atbus::node &n, atbus::endpoint *ep, int res) {
  return on_update_endpoint(n, ep, res);
}

int atapp_connector_atbus::on_remove_endpoint(const atbus::node &, atbus::endpoint *ep, int res) {
  if (ep == nullptr) {
    return res;
  }

  atbus::bus_id_t ep_bus_id = ep->get_id();
  auto iter = handles_.find(ep_bus_id);
  // Maybe destroyed
  if (iter == handles_.end()) {
    return res;
  }

  auto handle = iter->second;
  if (!handle) {
    remove_connection_handle(iter);
    return res;
  }

  // 不需要重连则直接移除handle
  if (!need_keep_handle(*handle)) {
    FWLOGINFO("atbus node {:#x} remove connection handle for {:#x} due to no need to keep it any more",
              get_owner()->get_app_id(), ep_bus_id);
    remove_connection_handle(iter);
    return res;
  }

  // 关闭时总线会同步移除端点，不再为即将关闭的句柄安排重连。
  if (get_owner()->is_closing()) {
    set_handle_unready(handle);
    remove_timer(handle);
    return res;
  }

  // 直连可能先于拓扑 PUT 恢复又断开，缓存的代理关系不保证仍有可用路由。
  const auto relation = get_owner()->get_topology_relation(ep_bus_id, nullptr);
  const bool direct_peer = handle->proxy_bus_id == 0 && (relation == atbus::topology_relation_type::kSameUpstreamPeer ||
                                                         relation == atbus::topology_relation_type::kOtherUpstreamPeer);
  // 首次转为 Unready 时会安排下次重连，本轮仍允许立即拨号。
  const bool schedule_on_unready = handle->reconnect_next_timepoint == std::chrono::system_clock::from_time_t(0);
  if (0 == handle->proxy_bus_id || get_available_next_hop(get_owner()->get_bus_node(), ep_bus_id) == 0) {
    set_handle_unready(handle, true);
  }

  do {
    // 如果不是正在等待连接，且是邻居/远方节点，则再检查一次是否允许直连。
    if (!direct_peer) {
      break;
    }

    if (check_flag(handle->flags, atbus_connection_handle_flags_t::kLostTopology)) {
      break;
    }

    if (check_flag(handle->flags, atbus_connection_handle_flags_t::kWaitForDiscoveryToConnect)) {
      break;
    }

    // 下游换绑可能回收旧代理，重拨前确认仍是原句柄。
    iter = handles_.find(ep_bus_id);
    if (iter == handles_.end() || iter->second != handle) {
      break;
    }
    FWLOGDEBUG("atbus node {:#x} on remove endpoint for {:#x} and try to reconnect immediately",
               get_owner()->get_app_id(), handle->current_bus_id);
    // 首次unready时schedule_on_unready为true，传入 try_direct_reconnect -> try_connect_to ->
    //   on_start_connect_to_same_or_other_upstream_peer 后立即触发重连
    // 后面schedule_on_unready为false，只是设置重连定时器
    if (EN_ATAPP_ERR_TOPOLOGY_DENY == try_direct_reconnect(handle, schedule_on_unready)) {
      // 直连不允许，移除handle
      FWLOGWARNING("atbus node {:#x} remove connection handle for {:#x} due to topology deny",
                   get_owner()->get_app_id(), ep_bus_id);
      remove_connection_handle(handle);
      return res;
    }
  } while (false);

  return res;
}

void atapp_connector_atbus::on_invalid_connection(const atbus::node & /*n*/, const atbus::connection * /*conn*/,
                                                  int /*res*/) {}

void atapp_connector_atbus::on_new_connection(const atbus::node &n, const atbus::connection *conn) {
  if (conn->is_connected()) {
    on_update_endpoint(n, conn->get_binding(), 0);
  }
}

void atapp_connector_atbus::on_close_connection(const atbus::node & /*n*/, const atbus::endpoint * /*ep*/,
                                                const atbus::connection * /*conn*/) {}

void atapp_connector_atbus::on_register(const atbus::node &n, const atbus::endpoint *ep, const atbus::connection *conn,
                                        int status) {
  if (ep == nullptr && conn != nullptr) {
    ep = conn->get_binding();
  }
  if (ep != nullptr) {
    on_update_endpoint(n, ep, status);
  }
}

void atapp_connector_atbus::set_handle_lost_topology(const atbus_connection_handle_ptr_t &handle) {
  if (!handle) {
    return;
  }
  handle->touch();
  if (check_flag(handle->flags, atbus_connection_handle_flags_t::kLostTopology)) {
    return;
  }

  set_flag(handle->flags, atbus_connection_handle_flags_t::kLostTopology, true);

  FWLOGDEBUG("atbus node {:#x} got lost topology for {:#x}", get_owner()->get_app_id(), handle->current_bus_id);

  const auto &conf = get_owner()->get_origin_configure().bus();
  std::chrono::microseconds lost_topology_timeout;
  protobuf_to_chrono_set_duration(lost_topology_timeout, conf.lost_topology_timeout());
  if (lost_topology_timeout <= std::chrono::microseconds(0)) {
    lost_topology_timeout = std::chrono::seconds(120);
  }
  handle->lost_topology_timeout =
      app::get_sys_now() + std::chrono::duration_cast<std::chrono::system_clock::duration>(lost_topology_timeout);
  update_timer(handle, handle->lost_topology_timeout);
}

void atapp_connector_atbus::set_handle_waiting_discovery(const atbus_connection_handle_ptr_t &handle) {
  if (!handle) {
    return;
  }
  handle->touch();

  const auto &node = get_owner()->get_bus_node();
  const auto topology_relation = node != nullptr ? node->get_topology_relation(handle->current_bus_id, nullptr)
                                                 : atbus::topology_relation_type::kInvalid;
  switch (topology_relation) {
    // 上游节点由atbus层自动重连，不需要等待服务发现数据
    case atbus::topology_relation_type::kImmediateUpstream:
    case atbus::topology_relation_type::kTransitiveUpstream:
    // 下游节点被动连接，不需要等待服务发现数据
    case atbus::topology_relation_type::kImmediateDownstream:
    case atbus::topology_relation_type::kTransitiveDownstream:
      return;

    default:
      break;
  }

  // 如果通过邻居/远方节点上游转发，也不需要等待当前服务发现重连
  if (handle->proxy_bus_id != 0) {
    return;
  }

  // 如果当前已有连接且连接可用，则不需要等待服务发现重连
  if (check_atbus_endpoint_available(node, handle->current_bus_id)) {
    return;
  }

  if (check_flag(handle->flags, atbus_connection_handle_flags_t::kWaitForDiscoveryToConnect)) {
    return;
  }

  FWLOGINFO("atbus node {:#x} set handle waiting discovery for {:#x}", get_owner()->get_app_id(),
            handle->current_bus_id);
  set_flag(handle->flags, atbus_connection_handle_flags_t::kWaitForDiscoveryToConnect, true);
}

void atapp_connector_atbus::resume_handle_discovery(const etcd_discovery_node &discovery) {
  auto iter = handles_.find(discovery.get_discovery_info().id());
  if (iter == handles_.end()) {
    return;
  }
  if (!iter->second) {
    remove_connection_handle(iter);
    return;
  }
  iter->second->touch();
  if (!check_flag(iter->second->flags, atbus_connection_handle_flags_t::kWaitForDiscoveryToConnect)) {
    return;
  }
  FWLOGDEBUG("atbus node {:#x} resume handle discovery for {:#x} and try to reconnect", get_owner()->get_app_id(),
             discovery.get_discovery_info().id());
  // 移除等待服务发现数据标记
  set_flag(iter->second->flags, atbus_connection_handle_flags_t::kWaitForDiscoveryToConnect, false);

  // 发起重连
  auto handle = iter->second;
  try_direct_reconnect(handle);
}

void atapp_connector_atbus::set_handle_ready(const atbus_connection_handle_ptr_t &handle, bool refresh_downstream) {
  if (!handle) {
    return;
  }
  handle->touch();

  // 上游重连时可能仍标记为就绪，需重新唤醒断网期间发送失败的下游。
  if (!refresh_downstream && check_flag(handle->flags, atbus_connection_handle_flags_t::kReady) &&
      handle->reconnect_retry_times == 0) {
    return;
  }
  set_flag(handle->flags, atbus_connection_handle_flags_t::kReady, true);
  set_flag(handle->flags, atbus_connection_handle_flags_t::kWaitForProxy, false);
  set_flag(handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended, false);
  handle->reconnect_retry_times = 0;
  handle->reconnect_next_timepoint = std::chrono::system_clock::from_time_t(0);

  FWLOGINFO("atbus node {:#x} set handle ready for {:#x}", get_owner()->get_app_id(), handle->current_bus_id);

  if (handle->app_handle != nullptr) {
    handle->app_handle->set_ready();
    auto *endpoint = handle->app_handle->get_endpoint();
    if (nullptr != endpoint) {
      if (endpoint->get_pending_message_size() > 0) {
        FWLOGINFO("atbus node {:#x} add_waker for {:#x} with {} pending messages(size: {})", get_owner()->get_app_id(),
                  endpoint->get_id(), endpoint->get_pending_message_count(), endpoint->get_pending_message_size());
        endpoint->add_waker(get_owner()->get_next_tick_time());
      }
    }
  }

  // 代理节点可用时要触发被代理节点的handle.set_ready() + endpoint::add_waker
  std::unordered_set<uint64_t> invalid_downstream;
  // Copy一份ID，防止递归调用的时候修改集合
  std::unordered_set<atbus::bus_id_t> copy_downstream_bus_id = handle->proxy_for_bus_id;
  for (auto downstream_handle_id : copy_downstream_bus_id) {
    auto iter = handles_.find(downstream_handle_id);
    if (iter == handles_.end() || !iter->second || iter->second->proxy_bus_id != handle->current_bus_id) {
      invalid_downstream.insert(downstream_handle_id);
      continue;
    }
    // 即使只有一个下游，物理代理也可能不在该目标当前的总线路径上。
    if (get_available_next_hop(get_owner()->get_bus_node(), downstream_handle_id) == 0) {
      continue;
    }
    // 中间代理可能一直就绪，仍需唤醒更深层发送失败的目标。
    set_handle_ready(iter->second, true);
  }

  for (auto id : invalid_downstream) {
    handle->proxy_for_bus_id.erase(id);
  }

  // 如果不再需要定时器（非丢失信息也非正在重连），则移除定时器
  if (!need_timer(handle)) {
    remove_timer(handle);
  }
}

void atapp_connector_atbus::set_handle_unready(const atbus_connection_handle_ptr_t &handle, bool proxy_disconnected) {
  if (!handle) {
    return;
  }

  const bool was_ready = check_flag(handle->flags, atbus_connection_handle_flags_t::kReady);
  set_flag(handle->flags, atbus_connection_handle_flags_t::kReady, false);
  ensure_reconnect_timer(handle);

  // 纯代理可能从未设置 kReady，但下游已复用可用的总线连接。
  if (!was_ready && handle->proxy_for_bus_id.empty()) {
    return;
  }

  FWLOGINFO("atbus node {:#x} set handle unready for {:#x}", get_owner()->get_app_id(), handle->current_bus_id);

  if (handle->app_handle) {
    handle->app_handle->set_unready();
  }

  // 代理节点重连期间，被代理下游节点的 handle.set_unready()
  std::unordered_set<uint64_t> invalid_downstream;
  std::unordered_set<atbus::bus_id_t> copy_downstream_bus_id = handle->proxy_for_bus_id;
  // Copy一份ID，防止递归调用的时候修改集合
  for (auto downstream_handle_id : copy_downstream_bus_id) {
    auto iter = handles_.find(downstream_handle_id);
    if (iter == handles_.end() || !iter->second || iter->second->proxy_bus_id != handle->current_bus_id) {
      invalid_downstream.insert(downstream_handle_id);
      continue;
    }
    set_handle_unready(iter->second);
    // 跨级代理断开时，目标自身可能没有收到 PUT。
    if (proxy_disconnected && iter->second->can_refresh_indirect_proxy()) {
      // 换绑可能同步释放原句柄，不能持有映射中元素的引用。
      auto downstream = iter->second;
      refresh_proxy_route(downstream, false);
    }
  }

  for (auto id : invalid_downstream) {
    handle->proxy_for_bus_id.erase(id);
  }
}

bool atapp_connector_atbus::need_timer(const atbus_connection_handle_ptr_t &handle) const noexcept {
  if (!handle) {
    return false;
  }

  if (check_flag(handle->flags, atbus_connection_handle_flags_t::kLostTopology)) {
    return true;
  }

  // 端点按消息期限唤醒待发队列。暂停重连或等待激活时无需重连定时器。
  if (check_flag(handle->flags, atbus_connection_handle_flags_t::kReady) ||
      check_flag(handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended) ||
      handle->is_proxy_waiting_for_activation()) {
    return false;
  }

  return true;
}

void atapp_connector_atbus::update_timer(const atbus_connection_handle_ptr_t &handle,
                                         atfw::util::time::time_utility::raw_time_t timeout) {
  if (!handle) {
    return;
  }
  handle->touch();

  if (handle->pending_timer_timeout != std::chrono::system_clock::from_time_t(0) && !handle->timer_handle.expired() &&
      handle->pending_timer_timeout <= timeout) {
    return;
  }

  remove_timer(handle);
  atfw::util::memory::weak_rc_ptr<atbus_connection_handle_data> weak_handle(handle);
  std::weak_ptr<atapp_connector_atbus> weak_self(shared_from_this());

  FWLOGDEBUG("atbus node {:#x} set timer for connection handle of bus id {:#x} timeout at {:%F %T}",
             get_owner()->get_app_id(), handle->current_bus_id, timeout);
  int res = get_owner()->add_custom_timer(
      timeout,
      [weak_handle, weak_self](time_t /*tick_time*/, const jiffies_timer_t::timer_t &) {
        atbus_connection_handle_ptr_t h = weak_handle.lock();
        if (!h) {
          return;
        }

        h->pending_timer_timeout = std::chrono::system_clock::from_time_t(0);
        h->touch();
        h->timer_handle.reset();

        std::shared_ptr<atapp_connector_atbus> self = weak_self.lock();
        if (!self) {
          return;
        }

        FWLOGDEBUG("atbus timer callback fired for bus id {:#x}, retry_times={}", h->current_bus_id,
                   h->reconnect_retry_times);

        const auto sys_now = app::get_sys_now();
        const auto deadline = h->lost_topology_timeout;
        if (check_flag(h->flags, atbus_connection_handle_flags_t::kLostTopology) && sys_now >= deadline) {
          FWLOGWARNING("atbus node {:#x} remove connection handle to bus id {:#x} for lost topology timeout",
                       self->get_owner()->get_app_id(), h->current_bus_id);
          // PUT 会撤销旧期限，仍需处理同一定时器上的重连。
          if (h->lost_topology_timeout == deadline) {
            self->remove_connection_handle(h);
            return;
          }
        }
        auto next_timer_timeout = h->lost_topology_timeout;

        // 就绪和暂停重连时都只保留拓扑失效定时器。
        if (check_flag(h->flags, atbus_connection_handle_flags_t::kReady) ||
            check_flag(h->flags, atbus_connection_handle_flags_t::kReconnectSuspended)) {
          if (next_timer_timeout != std::chrono::system_clock::from_time_t(0)) {
            self->update_timer(h, next_timer_timeout);
          }
          return;
        }

        // 重连时间未到则继续等待
        if (h->reconnect_next_timepoint > sys_now) {
          if (next_timer_timeout == std::chrono::system_clock::from_time_t(0) ||
              next_timer_timeout > h->reconnect_next_timepoint) {
            next_timer_timeout = h->reconnect_next_timepoint;
          }

          self->update_timer(h, next_timer_timeout);
          return;
        }

        if (!self->setup_reconnect_timer(h, next_timer_timeout)) {
          return;
        }
        self->try_direct_reconnect(h, true);
      },
      nullptr, &handle->timer_handle);
  if (res < 0) {
    FWLOGERROR(
        "atbus node {:#x} failed to add timer for connection handle of bus id {:#x}, error code: {}, "
        "timeout: {:%F %T}, timer_expired: {}, pending_timer_timeout: {:%F %T}",
        get_owner()->get_app_id(), handle->current_bus_id, res, timeout, handle->timer_handle.expired(),
        handle->pending_timer_timeout);
#if !defined(NDEBUG)
    handle->last_update_timer_error = res;
#endif
    return;
  }
#if !defined(NDEBUG)
  handle->last_update_timer_error = 0;
#endif
  handle->pending_timer_timeout = timeout;
}

void atapp_connector_atbus::remove_timer(const atbus_connection_handle_ptr_t &handle) {
  if (!handle) {
    return;
  }

  if (handle->pending_timer_timeout == std::chrono::system_clock::from_time_t(0) && handle->timer_handle.expired()) {
    return;
  }

  handle->touch();
  FWLOGDEBUG("atbus node {:#x} remove timer for connection handle of bus id {:#x} timeout at {:%F %T}",
             get_owner()->get_app_id(), handle->current_bus_id, handle->pending_timer_timeout);

  handle->pending_timer_timeout = std::chrono::system_clock::from_time_t(0);
  get_owner()->remove_custom_timer(handle->timer_handle);
}

void atapp_connector_atbus::ensure_reconnect_timer(const atbus_connection_handle_ptr_t &handle) {
  // 首次等待和发送失败都可能没有后续断链通知。已有退避由原定时器推进。
  if (handle->reconnect_next_timepoint != std::chrono::system_clock::from_time_t(0) ||
      check_flag(handle->flags, atbus_connection_handle_flags_t::kReady)) {
    return;
  }
  setup_reconnect_timer(handle, handle->lost_topology_timeout);
}

bool atapp_connector_atbus::setup_reconnect_timer(atbus_connection_handle_ptr_t handle,
                                                  std::chrono::system_clock::time_point previous_timeout) {
  if (get_owner()->is_closing() || check_flag(handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended)) {
    return false;
  }
  const auto &conf = get_owner()->get_origin_configure().bus();
  // 停止主动重连。已有队列等待总线恢复、新消息触发重拨或消息超时。
  const auto limit = conf.reconnect_max_try_times();
  if (limit > 0 && handle->reconnect_retry_times >= limit) {
    FWLOGWARNING("atbus node {:#x} reconnect to bus id {:#x} exceeded max try times {}, stop reconnecting",
                 get_owner()->get_app_id(), handle->current_bus_id, limit);
    if (!check_flag(handle->flags, atbus_connection_handle_flags_t::kReady)) {
      stop_reconnect(handle);
    }
    return false;
  }

  std::chrono::microseconds reconnect_max_interval;
  std::chrono::microseconds reconnect_cur_interval;
  protobuf_to_chrono_set_duration(reconnect_max_interval, conf.reconnect_max_interval());
  if (reconnect_max_interval <= std::chrono::microseconds(0)) {
    reconnect_max_interval = std::chrono::seconds(60);
  }
  protobuf_to_chrono_set_duration(reconnect_cur_interval, conf.reconnect_start_interval());
  if (reconnect_cur_interval <= std::chrono::microseconds(0)) {
    reconnect_cur_interval = std::chrono::seconds(8);
  }

  // 即便后续发现不能发起连接，也要计数器增加，避免无限等待
  uint32_t calc_interval = handle->reconnect_retry_times++;
  while (calc_interval > 0) {
    reconnect_cur_interval *= 2;
    if (reconnect_cur_interval >= reconnect_max_interval) {
      reconnect_cur_interval = reconnect_max_interval;
      break;
    }
    --calc_interval;
  }
  auto sys_now = app::get_sys_now();
  auto timeout = sys_now + std::chrono::duration_cast<std::chrono::system_clock::duration>(reconnect_cur_interval);
  handle->reconnect_next_timepoint = timeout;
  if (previous_timeout != std::chrono::system_clock::from_time_t(0) && previous_timeout < timeout) {
    timeout = previous_timeout;
  }

  update_timer(handle, timeout);
  return true;
}

int32_t atapp_connector_atbus::try_direct_reconnect(const atbus_connection_handle_ptr_t &handle,
                                                    bool should_scheduled) {
  if (!handle) {
    return EN_ATAPP_ERR_SUCCESS;
  }

  if (check_flag(handle->flags, atbus_connection_handle_flags_t::kReady) ||
      check_flag(handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended) ||
      !handle->can_reconnect_directly()) {
    return EN_ATAPP_ERR_SUCCESS;
  }

  // 丢失拓扑信息，等待数据恢复后再尝试连接，否则当前的链路可能是错的
  if (check_flag(handle->flags, atbus_connection_handle_flags_t::kLostTopology)) {
    return EN_ATAPP_ERR_SUCCESS;
  }

  atbus::topology_relation_type topology_relation = get_owner()->get_topology_relation(handle->current_bus_id, nullptr);
  switch (topology_relation) {
    // 上游节点由atbus层自动重连，不需要通过服务发现数据主动连接
    case atbus::topology_relation_type::kImmediateUpstream:
    case atbus::topology_relation_type::kTransitiveUpstream:
    // 下游节点被动连接
    case atbus::topology_relation_type::kImmediateDownstream:
    case atbus::topology_relation_type::kTransitiveDownstream:
      return EN_ATAPP_ERR_SUCCESS;

    default:
      break;
  }

  // 如果通过邻居/远方节点上游转发，也不需要等待当前服务发现重连
  if (handle->proxy_bus_id != 0) {
    return EN_ATAPP_ERR_SUCCESS;
  }

  // 如果正在等待服务发现数据，则先不用发起连接，等待数据
  if (check_flag(handle->flags, atbus_connection_handle_flags_t::kWaitForDiscoveryToConnect)) {
    return EN_ATAPP_ERR_SUCCESS;
  }

  auto discovery = get_owner()->get_discovery_node_by_id(handle->current_bus_id);
  if (!discovery) {
    FWLOGINFO("atbus node {:#x} set handle waiting discovery for {:#x}", get_owner()->get_app_id(),
              handle->current_bus_id);
    set_flag(handle->flags, atbus_connection_handle_flags_t::kWaitForDiscoveryToConnect, true);
    return EN_ATAPP_ERR_DISCOVERY_NOT_FOUND;
  }

  int32_t ret = try_connect_to(*discovery, handle->app_handle, false, should_scheduled ? handle.get() : nullptr);
  if (ret < 0) {
    FWLOGERROR("reconnect to bus id {:#x} failed with error code {}", handle->current_bus_id, ret);
  }

  return ret;
}

int32_t atapp_connector_atbus::try_connect_to(const etcd_discovery_node &discovery,
                                              const atapp_connection_handle::ptr_t &handle, bool allow_proxy,
                                              const atbus_connection_handle_data *scheduled_handle) {
  int32_t ret = on_start_connect_to_connected_endpoint(discovery, handle);
  if (ret != EN_ATAPP_ERR_TRY_NEXT) {
    return ret;
  }

  atbus::node::ptr_t node = get_owner()->get_bus_node();
  if (!node) {
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }

  uint64_t atbus_id = discovery.get_discovery_info().id();
  if (0 == atbus_id) {
    return EN_ATBUS_ERR_ATNODE_INVALID_ID;
  }
  atbus::topology_peer::ptr_t next_hop_try_peer = nullptr;
  atbus::topology_relation_type relation = node->get_topology_relation(atbus_id, &next_hop_try_peer);

  // 只有[邻居/远方节点]允许主动直连
  const atbus::topology_registry::ptr_t &topology_registry = node->get_topology_registry();
  do {
    if (relation != atbus::topology_relation_type::kOtherUpstreamPeer &&
        relation != atbus::topology_relation_type::kSameUpstreamPeer &&
        // kInvalid 关系先视为远方节点，后续等拓扑关系明确后会执行重连流程更新链路
        relation != atbus::topology_relation_type::kInvalid) {
      break;
    }

    const auto &topology_rule_conf = get_owner()->get_origin_configure().bus().topology().rule();
    if (!topology_rule_conf.allow_direct_connection()) {
      break;
    }

    if (topology_rule_conf.require_same_upstream() && relation != atbus::topology_relation_type::kSameUpstreamPeer) {
      break;
    }

    ret = on_start_connect_to_same_or_other_upstream_peer(discovery, relation, handle, topology_registry, allow_proxy,
                                                          scheduled_handle);
    if (ret != EN_ATAPP_ERR_TRY_NEXT) {
      return ret;
    }
  } while (false);

  if (next_hop_try_peer && (relation == atbus::topology_relation_type::kImmediateUpstream ||
                            relation == atbus::topology_relation_type::kTransitiveUpstream ||
                            relation == atbus::topology_relation_type::kImmediateDownstream ||
                            relation == atbus::topology_relation_type::kTransitiveDownstream)) {
    bind_topology_peer(mutable_connection_handle(atbus_id, handle), next_hop_try_peer->get_bus_id());
    return EN_ATAPP_ERR_SUCCESS;
  }

  if (!allow_proxy) {
    FWLOGERROR("atbus node {:#x} has no available address to connect to {:#x} and proxy is not allowed, give up",
               get_owner()->get_app_id(), atbus_id);
    return EN_ATAPP_ERR_NO_AVAILABLE_ADDRESS;
  }

  // 按拓扑关系 - 直接上游转发
  return on_start_connect_to_proxy_by_upstream(discovery, handle);
}

int32_t atapp_connector_atbus::on_start_connect_to_connected_endpoint(const etcd_discovery_node &discovery,
                                                                      const atapp_connection_handle::ptr_t &handle) {
  atbus::node::ptr_t node = get_owner()->get_bus_node();
  if (!node) {
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }

  uint64_t atbus_id = discovery.get_discovery_info().id();
  if (0 == atbus_id) {
    return EN_ATBUS_ERR_ATNODE_INVALID_ID;
  }

  // 自己总是允许
  if (node->get_id() == atbus_id) {
    auto conn_handle = mutable_connection_handle(atbus_id, handle);
    FWLOGDEBUG("atbus node {:#x} connect to {:#x} and set handle ready, because it's self", get_owner()->get_app_id(),
               atbus_id);
    set_handle_ready(conn_handle);
    return EN_ATAPP_ERR_SUCCESS;
  }

  // 直接上游总是允许
  const auto *upstream = node->get_upstream_endpoint();
  if (upstream != nullptr && upstream->get_id() == atbus_id) {
    auto conn_handle = mutable_connection_handle(atbus_id, handle);
    if (check_atbus_endpoint_available(node, atbus_id)) {
      FWLOGDEBUG("atbus node {:#x} connect to {:#x} and set handle ready, because it's direct upstream",
                 get_owner()->get_app_id(), atbus_id);
      set_handle_ready(conn_handle);
    } else {
      FWLOGDEBUG("atbus node {:#x} connect to {:#x} and set handle unready, because it's direct upstream",
                 get_owner()->get_app_id(), atbus_id);
      set_handle_unready(conn_handle);
    }
    return EN_ATAPP_ERR_SUCCESS;
  }

  // 优先使用已有直连
  const atbus::endpoint *ep = node->get_endpoint(atbus_id);
  if (ep != nullptr) {
    auto conn_handle = mutable_connection_handle(atbus_id, handle);
    if (check_atbus_endpoint_available(node, atbus_id)) {
      FWLOGDEBUG("atbus node {:#x} connect to {:#x} and set handle ready, because it's direct endpoint",
                 get_owner()->get_app_id(), atbus_id);
      set_handle_ready(conn_handle);
    } else {
      FWLOGDEBUG("atbus node {:#x} connect to {:#x} and set handle unready, because it's direct endpoint",
                 get_owner()->get_app_id(), atbus_id);
      set_handle_unready(conn_handle);
    }
    return EN_ATAPP_ERR_SUCCESS;
  }

  return EN_ATAPP_ERR_TRY_NEXT;
}

// NOLINTNEXTLINE(function-cognitive-complexity)
int32_t atapp_connector_atbus::on_start_connect_to_same_or_other_upstream_peer(
    const etcd_discovery_node &discovery, atbus::topology_relation_type relation,
    const atapp_connection_handle::ptr_t &handle, const atbus::topology_registry::ptr_t &topology_registry,
    bool allow_proxy, const atbus_connection_handle_data *scheduled_handle) {
  atbus::node::ptr_t node = get_owner()->get_bus_node();
  if (!node) {
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }

  const uint64_t atbus_id = discovery.get_discovery_info().id();
  if (0 == atbus_id) {
    return EN_ATBUS_ERR_ATNODE_INVALID_ID;
  }

  atbus::topology_peer::ptr_t target_peer = topology_registry->get_peer(atbus_id);
  bool allow_no_topology_peer = relation == atbus::topology_relation_type::kInvalid;
  if (!target_peer && !allow_no_topology_peer) {
    return EN_ATAPP_ERR_TOPOLOGY_UNKNOWN;
  }
  // 找到可用的直连代理ID和地址
  atbus::topology_peer::ptr_t proxy_peer = target_peer;
  atbus::bus_id_t connect_to_proxy_bus_id = 0;
  bool wait_for_discovery = false;
  atbus::channel::channel_address_t proxy_addr;
  for (; proxy_peer || allow_no_topology_peer; proxy_peer = proxy_peer ? proxy_peer->get_upstream() : nullptr) {
    // 仅仅第一层允许
    allow_no_topology_peer = false;

    // 不符合策略要求，跳过
    atbus::bus_id_t proxy_bus_id = 0;

    if (proxy_peer) {
      proxy_bus_id = proxy_peer->get_bus_id();
      if (!atbus::topology_registry::check_policy(atbus_topology_policy_rule_, *atbus_topology_data_,
                                                  proxy_peer->get_topology_data())) {
        if (allow_proxy) {
          continue;
        }
        return EN_ATAPP_ERR_TOPOLOGY_DENY;
      }
    } else {
      proxy_bus_id = atbus_id;
    }

    // 重连时只能尝试直连
    if (!allow_proxy && proxy_bus_id != atbus_id) {
      return EN_ATAPP_ERR_TOPOLOGY_DENY;
    }

    // 已建连或建连中的节点直接复用。缺少服务发现时停在当前节点，不能越过它。
    if (node->get_endpoint(proxy_bus_id) != nullptr) {
      connect_to_proxy_bus_id = proxy_bus_id;
      break;
    }
    auto proxy_discovery = get_owner()->get_discovery_node_by_id(proxy_bus_id);
    if (!proxy_discovery) {
      connect_to_proxy_bus_id = proxy_bus_id;
      wait_for_discovery = true;
      break;
    }

    int32_t gateway_size = proxy_discovery->get_ingress_size();
    proxy_discovery->reset_ingress_index();
    // 纯代理没有应用层句柄，仍需使用该代理自己的服务发现地址重连。
    for (int32_t i = 0; i < gateway_size; ++i) {
      atbus::channel::channel_address_t parsed_addr;
      const atapp::protocol::atapp_gateway &gateway = proxy_discovery->next_ingress_gateway();
      if (!get_owner()->match_gateway(gateway)) {
        continue;
      }
      atbus::channel::make_address(gateway.address(), parsed_addr);
      if (!check_address_connectable(parsed_addr, *proxy_discovery)) {
        continue;
      }

      proxy_addr = parsed_addr;
      break;
    }

    if (!proxy_addr.address.empty()) {
      connect_to_proxy_bus_id = proxy_bus_id;
      break;
    }
  }

  if (connect_to_proxy_bus_id == 0) {
    FWLOGDEBUG("atbus node {:#x} connect to {:#x} and no proxy address or proxy peer found, try next rule",
               get_owner()->get_app_id(), atbus_id);
    return EN_ATAPP_ERR_TRY_NEXT;
  }

  atbus_connection_handle_ptr_t proxy_conn_handle;
  atbus_connection_handle_ptr_t self_conn_handle;
  if (connect_to_proxy_bus_id == atbus_id) {
    self_conn_handle = mutable_connection_handle(atbus_id, handle);
    proxy_conn_handle = self_conn_handle;
  } else {
    proxy_conn_handle = mutable_connection_handle(connect_to_proxy_bus_id, nullptr);
    self_conn_handle = mutable_connection_handle(atbus_id, handle);
  }

  if (!try_bind_connection_handle_proxy(self_conn_handle, proxy_conn_handle)) {
    return EN_ATAPP_ERR_SUCCESS;
  }

  if (!wait_for_discovery && check_flag(proxy_conn_handle->flags, atbus_connection_handle_flags_t::kReady)) {
    FWLOGDEBUG("atbus node {:#x} connect to {:#x} and set handle ready, because it's proxy {:#x} is ready",
               get_owner()->get_app_id(), atbus_id, connect_to_proxy_bus_id);
    set_handle_ready(self_conn_handle);
    return EN_ATAPP_ERR_SUCCESS;
  }

  // 被动连接断开后改走目标直连，等本次选路结束再回收旧代理。
  auto old_proxy = self_conn_handle == proxy_conn_handle ? unbind_connection_handle_proxy(*self_conn_handle) : nullptr;
  auto cleanup_proxy = gsl::finally([this, &old_proxy]() { release_idle_proxy(old_proxy); });
  if (wait_for_discovery) {
    set_handle_waiting_discovery(proxy_conn_handle);
  }
  // 暂停期间只保留代理关系，等待被动连接或新的发送请求。
  if (check_flag(self_conn_handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended)) {
    return EN_ATAPP_ERR_SUCCESS;
  }
  FWLOGDEBUG("atbus node {:#x} connect to {:#x} and set handle unready, because it's proxy {:#x} is unready",
             get_owner()->get_app_id(), atbus_id, connect_to_proxy_bus_id);
  if (check_flag(self_conn_handle->flags, atbus_connection_handle_flags_t::kReady)) {
    set_handle_unready(self_conn_handle);
  } else if (self_conn_handle != proxy_conn_handle) {
    ensure_reconnect_timer(self_conn_handle);
  }

  if (proxy_addr.address.empty()) {
    if (wait_for_discovery) {
      set_flag(proxy_conn_handle->flags, atbus_connection_handle_flags_t::kDirectConnectRequested, true);
    }
    ensure_reconnect_timer(proxy_conn_handle);
    return EN_ATAPP_ERR_SUCCESS;
  }

  const bool requested = check_flag(proxy_conn_handle->flags, atbus_connection_handle_flags_t::kDirectConnectRequested);
  set_flag(proxy_conn_handle->flags, atbus_connection_handle_flags_t::kDirectConnectRequested, true);
  // 本轮已为同一个句柄计数并安排下次重连，不能用下次的时间拦截本轮拨号。
  if (scheduled_handle == nullptr) {
    // 首次明确选中此代理时可以复用等待定时器，已有拨号的退避期限保持不变。
    if (proxy_conn_handle->reconnect_next_timepoint > app::get_sys_now()) {
      if (requested) {
        return EN_ATAPP_ERR_SUCCESS;
      }
    } else if (!setup_reconnect_timer(proxy_conn_handle, std::chrono::system_clock::from_time_t(0))) {
      return EN_ATAPP_ERR_SUCCESS;
    }
  } else if (scheduled_handle != proxy_conn_handle.get()) {
    return EN_ATAPP_ERR_SUCCESS;
  }
  int res;
#ifdef ATBUS_MACRO_AUDP_V1
  if (0 == UTIL_STRFUNC_STRCASE_CMP("audp", proxy_addr.scheme.c_str())) {
    atbus::channel::io_stream_udp_connect_options options;
    options.expected_bus_id = connect_to_proxy_bus_id;
    atbus::connection::ptr_t pending;
    res = node->connect_audp(proxy_addr.address, options, pending);
  } else
#endif
  {
    res = node->connect(proxy_addr.address);
  }
  if (res != EN_ATBUS_ERR_SUCCESS) {
    FWLOGERROR(
        "atbus node {:#x} connect to proxy bus id {:#x} at address {} failed with error code {}(origin bus id {:#x})",
        get_owner()->get_app_id(), connect_to_proxy_bus_id, proxy_addr.address, res, atbus_id);
  } else {
    FWLOGINFO("atbus node {:#x} connecting to proxy bus id {:#x} at address {} success(origin bus id {:#x})",
              get_owner()->get_app_id(), connect_to_proxy_bus_id, proxy_addr.address, atbus_id);
  }
  return EN_ATAPP_ERR_SUCCESS;
}

bool atapp_connector_atbus::bind_topology_peer(const atbus_connection_handle_ptr_t &handle,
                                               atbus::bus_id_t next_hop_id) {
  // 暂停重连或等待激活的分支只绑定新代理，其他下游仍可通过它主动建连。
  const bool passive = check_flag(handle->flags, atbus_connection_handle_flags_t::kReconnectSuspended) ||
                       handle->is_proxy_waiting_for_activation();
  auto proxy = mutable_connection_handle(next_hop_id, nullptr);
  if (!try_bind_connection_handle_proxy(handle, proxy)) {
    return false;
  }

  // 物理连接由总线恢复或下游发起，重试定时器只负责限制等待时间。
  if (check_atbus_endpoint_available(get_owner()->get_bus_node(), next_hop_id)) {
    set_handle_ready(handle);
  } else if (!passive) {
    set_handle_unready(handle);
    ensure_reconnect_timer(proxy);
  }
  return true;
}

int32_t atapp_connector_atbus::on_start_connect_to_proxy_by_upstream(const etcd_discovery_node &discovery,
                                                                     const atapp_connection_handle::ptr_t &handle) {
  atbus::node::ptr_t node = get_owner()->get_bus_node();
  if (!node) {
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }

  const uint64_t atbus_id = discovery.get_discovery_info().id();
  if (0 == atbus_id) {
    return EN_ATBUS_ERR_ATNODE_INVALID_ID;
  }

  const auto *upstream = node->get_upstream_endpoint();
  const uint64_t upstream_atbus_id = upstream != nullptr ? upstream->get_id() : 0;
  if (upstream_atbus_id == 0) {
    FWLOGERROR("atbus node {:#x} connect to {:#x} failed because no upstream", get_owner()->get_app_id(), atbus_id);
    return EN_ATAPP_ERR_NO_AVAILABLE_ADDRESS;
  }

  auto proxy_conn_handle = mutable_connection_handle(upstream_atbus_id, nullptr);
  auto self_conn_handle = mutable_connection_handle(atbus_id, handle);
  if (!try_bind_connection_handle_proxy(self_conn_handle, proxy_conn_handle)) {
    return EN_ATAPP_ERR_SUCCESS;
  }

  if (check_atbus_endpoint_available(node, upstream_atbus_id)) {
    FWLOGDEBUG("atbus node {:#x} connect to {:#x} and set handle ready, because it's proxy {:#x} is ready",
               get_owner()->get_app_id(), atbus_id, upstream_atbus_id);
    set_handle_ready(self_conn_handle);
    return EN_ATAPP_ERR_SUCCESS;
  }
  FWLOGDEBUG("atbus node {:#x} connect to {:#x} and set handle unready, because it's proxy {:#x} is unready",
             get_owner()->get_app_id(), atbus_id, upstream_atbus_id);
  set_handle_unready(self_conn_handle);
  ensure_reconnect_timer(proxy_conn_handle);

  // 物理连接由总线恢复，重试定时器只负责限制等待时间。
  return EN_ATAPP_ERR_SUCCESS;
}

void atapp_connector_atbus::remove_connection_handle(const atbus_connection_handle_ptr_t &handle) {
  // 同一 ID 可能已经重建，只移除调用方持有的句柄。
  auto iter = handles_.find(handle->current_bus_id);
  if (iter != handles_.end() && iter->second == handle) {
    remove_connection_handle(iter);
  }
}

void atapp_connector_atbus::remove_connection_handle(const handle_map_t::iterator &iter) {
  if (iter == handles_.end()) {
    return;
  }

  auto handle_data = iter->second;
  handles_.erase(iter);
  if (!handle_data) {
    return;
  }

  if (last_connect_bus_id_ == handle_data->current_bus_id) {
    last_connect_bus_id_ = 0;
    last_connect_handle_.reset();
  }
  remove_timer(handle_data);
  auto upstream = unbind_connection_handle_proxy(*handle_data);

  // 拓扑超时会从代理开始向下清理。记录旧端点，防止清理下游时的回调替换了同 ID 的连接。
  atbus::endpoint::ptr_t proxy_endpoint;
  if (!handle_data->proxy_for_bus_id.empty() &&
      !check_flag(handle_data->flags, atbus_connection_handle_flags_t::kActiveConnection)) {
    auto node = get_owner()->get_bus_node();
    auto *ep = node ? node->get_endpoint(handle_data->current_bus_id) : nullptr;
    if (ep != nullptr &&
        should_disconnect_idle_proxy(node, handle_data->current_bus_id, handle_data->topology_upstream_bus_id)) {
      proxy_endpoint = ep->watch();
    }
  }

  set_flag(handle_data->flags, atbus_connection_handle_flags_t::kReady, false);
  {
    auto app_handle = std::move(handle_data->app_handle);
    if (app_handle) {
      app_handle->close();
    }
  }

  // 当前记录已从 handles_ 移除。下游只需清除反向关联，不能再通过同一 ID 解绑新建的代理。
  for (auto id : handle_data->proxy_for_bus_id) {
    auto downstream = handles_.find(id);
    if (downstream == handles_.end() || !downstream->second ||
        downstream->second->proxy_bus_id != handle_data->current_bus_id) {
      continue;
    }
    auto replacement = handles_.find(handle_data->current_bus_id);
    if (replacement != handles_.end() && replacement->second && replacement->second->proxy_for_bus_id.count(id) != 0) {
      continue;
    }

    downstream->second->proxy_bus_id = 0;
    remove_connection_handle(downstream);
  }

  if (proxy_endpoint && handles_.find(handle_data->current_bus_id) == handles_.end()) {
    auto node = get_owner()->get_bus_node();
    if (node && node->get_endpoint(handle_data->current_bus_id) == proxy_endpoint.get() &&
        should_disconnect_idle_proxy(node, handle_data->current_bus_id, handle_data->topology_upstream_bus_id)) {
      node->disconnect(handle_data->current_bus_id);
    }
  }
  release_idle_proxy(upstream);
}

bool atapp_connector_atbus::try_bind_connection_handle_proxy(const atbus_connection_handle_ptr_t &target,
                                                             const atbus_connection_handle_ptr_t &proxy) {
  if (!target || !proxy || target == proxy) {
    return true;
  }
  if (bind_connection_handle_proxy(target, *proxy)) {
    return true;
  }

  release_idle_proxy(proxy);
  ensure_reconnect_timer(target);
  return false;
}

bool atapp_connector_atbus::bind_connection_handle_proxy(const atbus_connection_handle_ptr_t &target_handle,
                                                         atbus_connection_handle_data &proxy) {
  auto &target = *target_handle;
  target.touch();
  proxy.touch();
  if (target.proxy_bus_id == proxy.current_bus_id) {
    return true;
  }
  if (proxy.current_bus_id == target.current_bus_id) {
    return false;
  }

  // 禁止成环检测：拓扑与已有代理链可能尚未同步，不能将节点挂到自己的下游。
  if (!target.proxy_for_bus_id.empty()) {
    auto id = proxy.proxy_bus_id;
    for (size_t remaining = handles_.size(); id != 0; --remaining) {
      if (id == target.current_bus_id || remaining == 0) {
        return false;
      }
      auto iter = handles_.find(id);
      if (iter == handles_.end() || !iter->second) {
        break;
      }
      id = iter->second->proxy_bus_id;
    }
  }

  auto old_proxy = unbind_connection_handle_proxy(target);
  target.proxy_bus_id = proxy.current_bus_id;
  proxy.proxy_for_bus_id.insert(target.current_bus_id);
  FWLOGINFO("atbus bind upstream {:#x} --> {:#x}", target.current_bus_id, proxy.current_bus_id);

  const bool suspended = check_flag(proxy.flags, atbus_connection_handle_flags_t::kReconnectSuspended);
  if (suspended) {
    // 只暂停新挂入的分支，保留原有下游的队列和重试状态。
    stop_reconnect(target_handle);
  }
  if (old_proxy || suspended) {
    release_idle_proxy(old_proxy);
    // 清理空分支或旧代理的同步回调可能已换绑，或用相同的 ID 重建了任一端。
    auto target_iter = handles_.find(target.current_bus_id);
    auto proxy_iter = handles_.find(proxy.current_bus_id);
    return target_iter != handles_.end() && target_iter->second.get() == &target && proxy_iter != handles_.end() &&
           proxy_iter->second.get() == &proxy && target.proxy_bus_id == proxy.current_bus_id;
  }
  return true;
}

atapp_connector_atbus::atbus_connection_handle_ptr_t atapp_connector_atbus::unbind_connection_handle_proxy(
    atbus_connection_handle_data &target) {
  if (target.proxy_bus_id == 0) {
    return nullptr;
  }

  auto iter = handles_.find(target.proxy_bus_id);
  target.touch();
  target.proxy_bus_id = 0;
  if (iter == handles_.end() || !iter->second) {
    return nullptr;
  }

  auto proxy = iter->second;
  proxy->touch();
  proxy->proxy_for_bus_id.erase(target.current_bus_id);
  FWLOGINFO("atbus unbind upstream {:#x} --x--> {:#x}", target.current_bus_id, proxy->current_bus_id);
  return proxy;
}

void atapp_connector_atbus::release_idle_proxy(const atbus_connection_handle_ptr_t &proxy) {
  if (!proxy || need_keep_handle(*proxy)) {
    return;
  }

  auto iter = handles_.find(proxy->current_bus_id);
  if (iter == handles_.end() || iter->second != proxy) {
    return;
  }

  auto node = get_owner()->get_bus_node();
  if (!check_flag(proxy->flags, atbus_connection_handle_flags_t::kActiveConnection) && node &&
      node->get_endpoint(proxy->current_bus_id) != nullptr &&
      should_disconnect_idle_proxy(node, proxy->current_bus_id, proxy->topology_upstream_bus_id)) {
    // disconnect 同步触发 on_remove_endpoint，由回调移除当前记录。
    node->disconnect(proxy->current_bus_id);
    return;
  }

  // 非本端拨号或没有物理连接时，仅移除记录不主动断开底层端点。
  remove_connection_handle(iter);
}

LIBATAPP_MACRO_NAMESPACE_END
