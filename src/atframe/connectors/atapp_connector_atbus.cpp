// Copyright 2026 atframework
//
// Created by owent

#include "atframe/connectors/atapp_connector_atbus.h"

#include <string/string_format.h>
#include <xxhash.h>
#include <gsl/util>

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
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
  // libatbus 最近确认该 ID 的直连 endpoint 可用，包括对端主动接入的连接。
  kBusEndpointAvailable = 0x01,
  // 同一 ID 的所有使用者共用一次拨号，收到总线回调或握手超时后解除占用。
  kDialing = 0x02,
  // 连接器记录的业务路由就绪状态，可经代理送达。纯代理复用直连的就绪状态。
  kReady = 0x08,
  // 显式请求的首次建连延迟到 watch 批次完成或总线时钟更新后执行。
  kDeferredInitialConnect = 0x10,
  // 等待服务发现、拓扑或可用入口。相关事件到达前复用等待结果。
  kWaitRouteChange = 0x100,
  // 首次 DELETE 时已有的直连尚未移除。宽限期内同 ID 新接入的连接不继承断连权限。
  kConnectedBeforeDelete = 0x200,

  // 偶数轮巡检发现可疑记录，留给下一轮复核。
  kCheckEven = 0x20,
  // 奇数轮巡检发现可疑记录，留给下一轮复核。
  kCheckOdd = 0x40,
  // 本轮巡检中，业务端点同时缺少拓扑和服务发现记录。
  kCheckUnregistered = 0x80,
  // 句柄被使用或状态改变时清除全部巡检标记，避免按过期结果回收。
  kCheckMask = kCheckEven | kCheckOdd | kCheckUnregistered,
};
using flag_t = atbus_connection_handle_flags_t;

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
  // 对于邻居和远方节点，atbus算法是找到target和其上游中有最早已有连接的那一个
  if (node != nullptr &&
      0 == node->get_peer_channel(target, &atbus::endpoint::get_data_connection, &next_hop, nullptr, nullptr) &&
      next_hop != nullptr && next_hop->is_available()) {
    return next_hop->get_id();
  }
  return 0;
}

// 直属或跨级上下游的首跳由总线维护，只有邻居需要枚举主动连接的入口。
static bool is_bus_managed_route(atbus::topology_relation_type relation) noexcept {
  using relation_t = atbus::topology_relation_type;
  return relation == relation_t::kImmediateUpstream || relation == relation_t::kTransitiveUpstream ||
         relation == relation_t::kImmediateDownstream || relation == relation_t::kTransitiveDownstream;
}

// 到达链尾后切换到对方的起点，抵消两条父链的深度差。在最近公共上游相遇，或同时到达 nullptr。
static const atbus::topology_peer *find_common_upstream(const atbus::topology_peer *local,
                                                        const atbus::topology_peer *remote) noexcept {
  const auto *left = local;
  const auto *right = remote;
  while (left != right) {
    left = left != nullptr ? left->get_upstream().get() : remote;
    right = right != nullptr ? right->get_upstream().get() : local;
  }
  return left;
}

static const atbus::connection *get_idle_proxy_connection(const atbus::node::ptr_t &node, atbus::bus_id_t bus_id,
                                                          atbus::bus_id_t topology_upstream_bus_id) noexcept {
  if (!node || node->get_self_endpoint() == nullptr || 0 == bus_id) {
    return nullptr;
  }

  const atbus::endpoint *upstream = node->get_upstream_endpoint();
  if ((upstream != nullptr && upstream->get_id() == bus_id) || topology_upstream_bus_id == node->get_id()) {
    return nullptr;
  }

  const auto relation = node->get_topology_relation(bus_id, nullptr);
  if (is_bus_managed_route(relation)) {
    return nullptr;
  }
  return node->get_self_endpoint()->get_ctrl_connection(node->get_endpoint(bus_id));
}

static std::chrono::microseconds retry_interval(const protocol::atbus_configure &conf, uint32_t &level);

}  // namespace

struct ATFW_UTIL_SYMBOL_LOCAL atapp_connector_atbus::atbus_connection_handle_data {
  atapp_connection_handle::ptr_t app_handle;
  uint32_t flags = 0;
  uint32_t reconnect_retry_times = 0;
  // 仅在实际提交拨号后推进，同一物理节点的多个使用者共享入口顺序。
  int32_t next_ingress = 0;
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
  size_t attempts = 0;
#endif

  bool has_topology_deadline() const noexcept {
    return lost_topology_timeout != atfw::util::time::time_utility::raw_time_t{};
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
  const auto &bus = get_owner()->get_origin_configure().bus();
  const auto &topology_data_conf = bus.topology().data();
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

    // 本端也会收到拓扑 PUT。仅拓扑数据变化时等回传再刷新，避免重复遍历业务端点。
    if (get_owner()->get_service_discovery_module()) {
      get_owner()->get_service_discovery_module()->set_maybe_update_keepalive_topology_value();
    }
  }

  const auto &rule = bus.topology().rule();
  atbus::topology_policy_rule policy;
  policy.require_same_process = rule.require_same_process();
  policy.require_same_hostname = rule.require_same_host();
  policy.require_label_values.reserve(static_cast<size_t>(rule.match_label_size()));
  for (const auto &label : rule.match_label()) {
    auto &values = policy.require_label_values[label.first];
    values.reserve(static_cast<size_t>(label.second.value_size()));
    values.insert(label.second.value().begin(), label.second.value().end());
  }

  // 只记录策略对象以外的选路输入。标签按键值对独立计算，忽略 protobuf map 的遍历顺序。
  const auto &metadata = get_owner()->get_metadata();
  auto hash = [](const std::string &value, uint64_t seed) {
    return XXH3_64bits_withSeed(value.data(), value.size(), seed);
  };
  uint64_t config = hash(metadata.scope(), get_owner()->get_bus_inherited_labels_hash());
  config = hash(metadata.namespace_name(), config);
  config = hash(bus.proxy(), config);
  for (const auto &label : metadata.labels()) {
    config ^= hash(label.second, hash(label.first, LIBATAPP_MACRO_HASH_MAGIC_NUMBER));
  }
  config ^= (rule.allow_direct_connection() ? 1u : 0u) | (rule.require_same_upstream() ? 2u : 0u);
  if (route_config_hash_ == config && policy.require_same_process == atbus_topology_policy_rule_.require_same_process &&
      policy.require_same_hostname == atbus_topology_policy_rule_.require_same_hostname &&
      policy.require_label_values == atbus_topology_policy_rule_.require_label_values) {
    return;
  }

  route_config_hash_ = config;
  atbus_topology_policy_rule_ = std::move(policy);
  // 本地策略不随拓扑发布。复用分组唤醒，保留已安排的重试，不在 reload 中发起连接。
  invalidate(get_owner()->get_app_id());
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
                                                                   atapp_endpoint &endpoint,
                                                                   const atbus::channel::channel_address_t &,
                                                                   const atapp_connection_handle::ptr_t &handle) {
  const auto id = discovery.get_discovery_info().id();
  if (id == 0 || handle == nullptr || (endpoint.get_id() != 0 && id != endpoint.get_id())) {
    return EN_ATBUS_ERR_ATNODE_INVALID_ID;
  }
  if (last_connect_bus_id_ == id && last_connect_handle_.lock() == handle) {
    return last_connect_result_;
  }
  if (!get_owner()->get_bus_node() || get_owner()->is_closing()) {
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }

  if (!get_owner()->get_origin_configure().bus().topology().rule().allow_direct_connection() &&
      get_owner()->get_bus_node()->get_upstream_endpoint() == nullptr &&
      !check_atbus_endpoint_available(get_owner()->get_bus_node(), id)) {
    const auto relation = get_owner()->get_topology_relation(id, nullptr);
    if (relation == atbus::topology_relation_type::kSameUpstreamPeer ||
        relation == atbus::topology_relation_type::kOtherUpstreamPeer) {
      // 没有句柄可接收策略重载通知。有待发消息时由队列定期重新匹配入口。
      endpoint.flags_ |= atapp_endpoint::kRetryConnectorBinding;
      // 替换本次入口匹配的默认唤醒，不能推迟已有消息到期或空闲回收。
      // 不允许直连时，邻居跟随上游的Ready状态，所以这里设置重试，且取消立即唤醒。
      if (endpoint.nearest_waker_ == get_owner()->get_next_tick_time()) {
        atapp_endpoint::internal_accessor::cancel_waker(endpoint);
        uint32_t level = 0;
        const auto retry = app::get_sys_now() + retry_interval(get_owner()->get_origin_configure().bus(), level);
        const auto deadline = endpoint.get_pending_message_count() == 0 ? endpoint.get_gc_timepoint()
                                                                        : endpoint.get_next_pending_message_timeout();
        endpoint.add_waker((std::min)(retry, deadline));
      }
      last_connect_bus_id_ = id;
      last_connect_handle_ = handle;
      last_connect_result_ = EN_ATAPP_ERR_NO_AVAILABLE_ADDRESS;
      return last_connect_result_;
    }
  }
  auto target = mutable_connection_handle(id, handle);
  // atbus的所有主动发起的handle都允许重试
  handle->request_retry_preparation();
  handle->set_route_dirty(true);
  if (get_owner()->route_changes_ != nullptr) {
    // 显式创建的首次建连留到批次结束后。普通 PUT 不授予空闲目标拨号权。
    set_flag(target->flags, flag_t::kDeferredInitialConnect, true);
  } else {
    refresh_route(target, true);
  }
  if (check_flag(target->flags, flag_t::kDeferredInitialConnect)) {
    endpoint.request_pending_message_notification();
  }
  if (!handle->is_ready()) {
    // on_start_connect 返回后才绑定端点。先订阅空闲超时通知，首次唤醒时再按队列状态安排 GC。
    endpoint.flags_ |= atapp_endpoint::kNotifyOnIdleTimeout;
  }
  last_connect_bus_id_ = id;
  last_connect_handle_ = handle;
  last_connect_result_ = EN_ATAPP_ERR_SUCCESS;
  return last_connect_result_;
}

LIBATAPP_MACRO_API int32_t atapp_connector_atbus::on_close_connection(atapp_connection_handle &handle) {
  auto iter = handles_.find(handle.get_private_data_u64());
  if (iter != handles_.end()) {
    auto target = iter->second;
    if (!target || target->app_handle.get() != &handle) {
      return EN_ATBUS_ERR_SUCCESS;
    }
    auto old = unbind_connection_handle_proxy(*target);
    target->app_handle.reset();
    set_flag(target->flags, flag_t::kDeferredInitialConnect, false);
    set_flag(target->flags, flag_t::kReady, check_flag(target->flags, flag_t::kBusEndpointAvailable));
    // 业务句柄退出不影响同 ID 的物理连接及其其他使用者。
    release_idle_handle(target, false);
    release_idle_handle(old, true);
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
      mark_dirty(target);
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

LIBATAPP_MACRO_API void atapp_connector_atbus::on_discovery_event(etcd_discovery_action_t,
                                                                  const etcd_discovery_node::ptr_t &discovery,
                                                                  bool route_changed) {
  if (route_changed && discovery != nullptr) {
    invalidate(discovery->get_discovery_info().id());
  }
}

LIBATAPP_MACRO_API void atapp_connector_atbus::remove_topology_peer(atbus::bus_id_t id) {
  if (id == 0 || get_owner()->is_closing()) {
    return;
  }
  // 重复 DELETE 不能认领后来接入的连接，也不能推迟原有清理期限。
  auto iter = handles_.find(id);
  if (iter != handles_.end() && !iter->second->has_topology_deadline()) {
    const auto &handle = iter->second;
    const bool connected = check_flag(handle->flags, flag_t::kBusEndpointAvailable);
    // 无使用者的旧连接已在等待断开。冷却或握手中的记录仍按两个期限中较早的一个调度。
    if (!connected || handle->app_handle || !handle->proxy_for_bus_id.empty()) {
      set_flag(handle->flags, flag_t::kConnectedBeforeDelete, connected);
      set_handle_lost_topology(handle);
    }
  }
  invalidate(id);
}

LIBATAPP_MACRO_API void atapp_connector_atbus::update_topology_peer(atbus::bus_id_t id, atbus::bus_id_t parent,
                                                                    const atbus::topology_data::ptr_t &) {
  auto iter = handles_.find(id);
  if (iter != handles_.end()) {
    auto handle = iter->second;
    handle->topology_upstream_bus_id = parent;
    if (handle->has_topology_deadline()) {
      set_flag(handle->flags, flag_t::kConnectedBeforeDelete, false);
      handle->lost_topology_timeout = {};
      // 定时器里没丢失拓扑时只会执行 release_idle_handle(), 下面已经执行了，所以定时器就不需要了
      remove_timer(handle);
      // 拓扑恢复不改变物理退避，也不关闭等待期间接入的连接。
      release_idle_handle(handle, false);
    }
  }
  invalidate(id);
}

void atapp_connector_atbus::mark_dirty(const atbus_connection_handle_ptr_t &handle) {
  if (handle->app_handle == nullptr || handle->app_handle->is_closing()) {
    return;
  }
  handle->app_handle->set_route_dirty(true);
  auto *ep = handle->app_handle->get_endpoint();
  if (ep != nullptr && ep->get_pending_message_count() != 0) {
    ep->add_waker(get_owner()->get_next_tick_time());
  }
}

void atapp_connector_atbus::invalidate(uint64_t id, bool physical_ready) {
  if (id == 0 || get_owner()->is_closing() || (handles_.empty() && get_owner()->endpoint_index_by_id_.empty())) {
    return;
  }
  auto *batch = get_owner()->route_changes_;
  if (batch != nullptr) {
    batch->push_back(id);
    return;
  }
  invalidate_routes({id}, physical_ready);
}

void atapp_connector_atbus::invalidate_routes(const std::vector<uint64_t> &roots, bool physical_ready) {
  if (roots.empty() || (handles_.empty() && get_owner()->endpoint_index_by_id_.empty())) {
    return;
  }
  constexpr unsigned kSlots = 16;
  const auto now = app::get_sys_now();
  const auto next = (std::max)(get_owner()->get_next_tick_time(), now);
  const auto interval = get_owner()->get_configure_timer_interval();
  unsigned wake_slot = 0;
  auto invalidate_target = [&](uint64_t id) {
    atapp_endpoint *ep = nullptr;
    auto iter = handles_.find(id);
    const bool bound = iter != handles_.end() && iter->second->app_handle;
    if (bound) {
      auto &handle = iter->second->app_handle;
      // 单个物理首跳 Ready 时，连接就绪通知已处理它的直接使用者。
      // 仍要遍历其下游，其他目标可能需要切换到这个新首跳。
      if (handle->is_closing() || (physical_ready && iter->second->proxy_bus_id == roots.front())) {
        return;
      }
      handle->set_route_dirty(true);
      ep = handle->get_endpoint();
    } else {
      // 首次匹配可能受拓扑策略限制。查索引时不触碰无关端点的巡检状态。
      const auto &endpoints = get_owner()->endpoint_index_by_id_;
      auto found = endpoints.find(id);
      if (found == endpoints.end() || found->second->has_connection_handle() || !found->second->get_discovery()) {
        return;
      }
      ep = found->second.get();
    }
    if (ep == nullptr || ep->get_pending_message_count() == 0) {
      return;
    }
    if (!bound) {
      ep->flags_ |= atapp_endpoint::kRetryConnectorBinding;
    }
    if (physical_ready) {
      ep->add_waker(next);
      return;
    }

    // 保留已有的物理重试。尚未绑定的策略检查可以由拓扑变更提前触发。
    const auto deadline = ep->get_next_pending_message_timeout();
    if (ep->nearest_waker_ > now && ep->nearest_waker_ < deadline &&
        (bound || ep->nearest_waker_ < next + interval * kSlots)) {
      return;
    }
    if (next < deadline) {
      // 小批量尽快处理，大批量按遍历顺序分组，节点 ID 不必均匀分布。
      constexpr unsigned kGroupSize = 4;
      const auto step = (std::min)(interval, (deadline - next) / static_cast<int>(kSlots));
      ep->add_waker(next + step * static_cast<int>(wake_slot++ / kGroupSize % kSlots));
    }
  };
  // 只有同一批内稳定的拓扑才可剪枝。中间层没有句柄或仍为 Dirty 时，叶子可能刚刚刷新过。
  std::unordered_set<uint64_t> visited;
  std::vector<uint64_t> pending(roots);
  // 展开标记唤醒下游节点
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (roots.size() > 1 && !visited.insert(id).second) {
      continue;
    }
#if !defined(NDEBUG)
    ++test_route_visits_;
#endif
    if (id == get_owner()->get_app_id()) {
      for (const auto &entry : get_owner()->endpoint_index_by_id_) {
        invalidate_target(entry.first);
      }
      return;
    }
    invalidate_target(id);
    auto peer = get_owner()->get_topology_peer(id);
    if (peer != nullptr) {
      peer->foreach_downstream([&pending](const atbus::topology_peer::ptr_t &child) {
        pending.push_back(child->get_bus_id());
        return true;
      });
    }
  }
  // 物理就绪已同步通知直接使用者，只需从拓扑发现可能切换首跳的目标。
  if (physical_ready) {
    return;
  }
  // 拓扑迁移和删除后，旧使用者可能已不属于上面的子树。
  // 唤醒上游，可能要移除
  for (auto id : roots) {
    // 上面已经收集了本批所有根。重复 PUT 也只遍历一次该物理节点的反向集合。
    if (roots.size() > 1 && visited.erase(id) == 0) {
      continue;
    }
    auto iter = handles_.find(id);
    if (iter == handles_.end()) {
      continue;
    }
    for (auto child : iter->second->proxy_for_bus_id) {
#if !defined(NDEBUG)
      ++test_proxy_visits_;
#endif
      invalidate_target(child);
    }
  }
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
  return iter->second->has_topology_deadline();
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
    if (!iter->second->proxy_for_bus_id.empty()) {
      notify_atbus_endpoint_available(iter->second, true);
    }
    if (iter->second->app_handle) {
      iter->second->app_handle->set_route_dirty(false);
    }
    set_handle_ready(iter->second);
  }
}

LIBATAPP_MACRO_API void atapp_connector_atbus::test_set_handle_unready_by_bus_id(atbus::bus_id_t target_bus_id) {
  auto iter = handles_.find(target_bus_id);
  if (iter != handles_.end() && iter->second) {
    if (!iter->second->proxy_for_bus_id.empty()) {
      notify_atbus_endpoint_available(iter->second, false);
    }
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
  info.active = iter->second->app_handle != nullptr;
  info.dirty = info.active && iter->second->app_handle->route_dirty();
  info.dialing = check_flag(iter->second->flags, flag_t::kDialing);
  info.attempts = iter->second->attempts;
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
    // 重新绑定取消空闲回收。物理退避仍以原 reconnect_next_timepoint 为准。
    if (!data->app_handle && data->proxy_for_bus_id.empty() && !data->has_topology_deadline() &&
        !data->timer_handle.expired()) {
      remove_timer(data);
      // 未收到服务发现或短期由拓扑冲突时，先设置lost定时器，如果一直没被修复则要移除
      if (is_topology_blocked(bus_id)) {
        set_handle_lost_topology(data);
      }
    }
    if (handle && data->app_handle != handle) {
      data->app_handle = handle;
      set_flag(data->flags, flag_t::kReady, false);
    }
    return data;
  }

  auto node = get_owner()->get_bus_node();
  // 先保存当前直属上游。拓扑更新后，旧代理解绑时可能已无法从总线查到旧关系。
  auto topology_peer = get_owner()->get_topology_peer(bus_id);
  atbus::bus_id_t topology_upstream_bus_id = 0;
  if (topology_peer && topology_peer->get_upstream() != 0) {
    topology_upstream_bus_id = topology_peer->get_upstream()->get_bus_id();
  }

  atbus_connection_handle_ptr_t ret = create_connection_handle(bus_id, topology_upstream_bus_id, handle);
  // 纯代理可能在物理连接就绪后才创建，此时还没有下游需要唤醒。
  if (check_atbus_endpoint_available(node, bus_id)) {
    set_flag(ret->flags, flag_t::kBusEndpointAvailable, true);
    set_flag(ret->flags, atbus_connection_handle_flags_t::kReady, true);
  }
  handles_[bus_id] = ret;

  // 未收到服务发现或短期由拓扑冲突时，先设置lost定时器，如果一直没被修复则要移除
  if (is_topology_blocked(bus_id)) {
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
  // 握手占位由总线回调或超时清理。巡检提前删除会允许重复建连。
  if (check_flag(handle->flags, flag_t::kDialing) || handle->reconnect_next_timepoint > app::get_sys_now()) {
    return false;
  }
  const bool has_timer = !handle->timer_handle.expired();
  if (!has_timer && handle->has_topology_deadline()) {
    update_timer(handle, handle->lost_topology_timeout);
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
    if (handle->has_topology_deadline() ||
        (!handle->app_handle && handle->pending_timer_timeout > app::get_sys_now())) {
      return false;
    }
  } else {
    const bool active = handle->app_handle != nullptr;
    const bool ready =
        check_flag(handle->flags, flag_t::kReady) || (handle->app_handle && handle->app_handle->is_ready());
    if (active && ready) {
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

bool atapp_connector_atbus::is_topology_blocked(uint64_t id) const noexcept {
  // 服务发现先更新缓存再通知 app。缺少 PUT 或新边因成环尚未提交时，不能使用总线中的占位或旧关系。
  const auto &owner = *get_owner();
  const auto &discovery = owner.get_service_discovery_module();
  return !discovery || discovery->get_topology_info_set().count(id) == 0 || owner.pending_topology_.count(id) != 0;
}

struct ATFW_UTIL_SYMBOL_LOCAL atapp_connector_atbus::route {
  uint64_t id = 0;
  atbus::channel::channel_address_t address;
  int32_t next_ingress = 0;
  bool blocked = false;
};

atapp_connector_atbus::route atapp_connector_atbus::resolve_route(const atbus_connection_handle_data &target,
                                                                  atbus::topology_relation_type relation,
                                                                  const atbus::topology_peer::ptr_t &next) {
  const auto &node = get_owner()->get_bus_node();
  const auto id = target.current_bus_id;
  route result;
  result.id = id;
  if (node->get_id() == id) {
    return result;
  }

  if (is_topology_blocked(id)) {
    result.blocked = true;
    return result;
  }
  // libatbus 优先使用目标自身的直连。拓扑迁移不必改走代理，断开后再按新关系选路。
  if (check_flag(target.flags, flag_t::kBusEndpointAvailable)) {
    return result;
  }
  using relation_t = atbus::topology_relation_type;
  if (next && (relation == relation_t::kImmediateDownstream || relation == relation_t::kTransitiveDownstream)) {
    // 下游只能等待对方接入。DELETE 可能保留带下游的占位节点和已失效的父指针。
    if (relation == relation_t::kTransitiveDownstream) {
      auto hop = get_owner()->get_topology_peer(id);
      while (hop && hop != next) {
        hop = hop->get_upstream();
        if (!hop || is_topology_blocked(hop->get_bus_id())) {
          // 断边恢复前不能绑定旧首跳，否则其被动接入会绕过这里的校验。
          result.blocked = true;
          return result;
        }
      }
    }
    result.id = next->get_bus_id();
    return result;
  }

  const auto &rule = get_owner()->get_origin_configure().bus().topology().rule();
  // 邻居或远方节点，查找邻居直连
  if (!is_bus_managed_route(relation) && rule.allow_direct_connection() &&
      (!rule.require_same_upstream() || relation == relation_t::kSameUpstreamPeer)) {
    auto hop = get_owner()->get_topology_peer(id);
    const atbus::topology_peer *common = nullptr;
    // 按目标到祖先的顺序检查当前候选自身的物理连接。绝不沿候选的业务代理关系继续查找。
    while (hop) {
      result.id = hop->get_bus_id();
      if (result.id != id && is_topology_blocked(result.id)) {
        // 停在缺少有效 PUT 的候选。保留反向绑定，不能使用它的连接或越过它继续查找。
        result.blocked = true;
        return result;
      }
      // 公共上游只能经本端直属上游转发，连接恢复由总线负责。
      if (hop.get() == common) {
        break;
      }
      const bool allowed = atbus::topology_registry::check_policy(atbus_topology_policy_rule_, *atbus_topology_data_,
                                                                  hop->get_topology_data());
      // 已有连接，直接使用
      if (allowed && node->get_endpoint(result.id) != nullptr) {
        return result;
      }
      if (allowed) {
        auto iter = handles_.find(result.id);
        if (iter != handles_.end() && check_flag(iter->second->flags, flag_t::kDialing)) {
          return result;
        }
        auto discovery = get_owner()->get_discovery_node_by_id(result.id);
        if (!discovery) {
          // 合法候选可被动接入，缺少记录时保留该绑定，不再向上查找。
          result.blocked = true;
          return result;
        }
        const auto count = discovery->get_ingress_size();
        const int32_t start =
            iter == handles_.end() || iter->second->next_ingress >= count ? 0 : iter->second->next_ingress;
        discovery->set_ingress_index(start);
        for (int32_t i = 0; i < count; ++i) {
          const auto &gateway = discovery->next_ingress_gateway();
          if (!get_owner()->match_gateway(gateway)) {
            continue;
          }
          atbus::channel::channel_address_t addr;
          atbus::channel::make_address(gateway.address(), addr);
          if (!addr.address.empty() && check_address_connectable(addr, *discovery)) {
            result.address = std::move(addr);
            result.next_ingress = static_cast<int32_t>((static_cast<int64_t>(start) + i + 1) % count);
            // 同步失败的地址可能仍由总线占用。只在同一候选内轮换，不改变握手过期顺序。
            if (count == 1 || connecting_.empty() ||
                connecting_.find(result.address.address, false) == connecting_.end()) {
              break;
            }
          }
        }
        // 全部占用时仍停在当前候选，由 ensure_connection 去重并沿用原重试期限。
        if (!result.address.address.empty()) {
          return result;
        }
      }
      if (!next) {
        break;
      }
      hop = hop->get_upstream();
      // 只有目标本身不可用、确实需要检查祖先时才查找分界点。
      if (result.id == id && hop && next->get_bus_id() != id) {
        common = find_common_upstream(next.get(), hop.get());
      }
    }
  }
  // 直属、跨级上游和邻居回退统一跟随总线当前的直属上游。旧代理可能属于另一棵子树。
  const auto *upstream = node->get_upstream_endpoint();
  if (upstream != nullptr) {
    result.id = upstream->get_id();
    result.blocked = is_topology_blocked(result.id);
  } else {
    // 断链时 next 是本端直属上游或目标自身，保留被动唤醒关系。
    result.id = next ? next->get_bus_id() : id;
    result.blocked = true;
  }
  return result;
}

void atapp_connector_atbus::refresh_route(const atbus_connection_handle_ptr_t &target, bool initial) {
  auto *owner = get_owner();
  auto handle = target->app_handle;
  if (!handle || handle->is_closing() || owner->is_closing() || !owner->get_bus_node()) {
    return;
  }
  auto *ep = handle->get_endpoint();
  // 回调中重入，设置waker再重新查询路由
  if (owner->route_changes_ != nullptr) {
    mark_dirty(target);
    return;
  }

  // 非初始化时，endpoint无效说明后面被移除了，可以忽略刷新路由
  if (!initial && (ep == nullptr || ep->get_id() != target->current_bus_id)) {
    return;
  }

  // 同一代理的后续请求直接沿用先到者预占的期限，不重复枚举地址或检查下游。
  const bool reuse = !initial && !handle->route_dirty();
  const auto peer_id = target->proxy_bus_id != 0 ? target->proxy_bus_id : target->current_bus_id;
  if (reuse) {
    // 等待期间追加消息只需入队，事件会使路由失效或直接恢复合法首跳。
    if (check_flag(target->flags, flag_t::kWaitRouteChange)) {
      return;
    }
    auto iter = handles_.find(peer_id);
    // 追加消息沿用队首唤醒，即使重试被队首超时截短。首条入队、脏路由和定时补发不走这里。
    const bool appending =
        (ep->flags_ & (atapp_endpoint::kPreparing | atapp_endpoint::kRetrying)) == atapp_endpoint::kPreparing;
    if (appending && ep->nearest_waker_ > app::get_sys_now() && iter != handles_.end()) {
      const auto &peer = iter->second;
      if (check_flag(peer->flags, flag_t::kBusEndpointAvailable)) {
        // 未绑定的旧首跳断开可能没有通知，实际通道切换后应立即恢复。
        if (get_available_next_hop(owner->get_bus_node(), target->current_bus_id) != peer_id) {
          return;
        }
      } else if (peer->reconnect_next_timepoint != std::chrono::system_clock::from_time_t(0) ||
                 owner->get_bus_node()->get_endpoint(peer_id) != nullptr) {
        // 已拨号或已注册时无需重复查询拓扑。纯被动等待仍须核对首跳。
        return;
      }
    }
    // 握手可能超过退避期限。路由未失效时只保留队列的下一次检查，不再沿途枚举地址。
    if (iter != handles_.end() && !check_flag(iter->second->flags, flag_t::kBusEndpointAvailable) &&
        (check_flag(iter->second->flags, flag_t::kDialing) ||
         iter->second->reconnect_next_timepoint > app::get_sys_now())) {
      schedule_retry(target, iter->second, true);
      return;
    }
  }
  atbus::topology_peer::ptr_t next;
  const auto relation = owner->get_bus_node()->get_topology_relation(target->current_bus_id, &next);
  // 上游由总线自动重连，下游等待对方接入。首跳变化或已被动就绪时仍需刷新。
  if (reuse && !handle->is_ready() && next && next->get_bus_id() == peer_id && is_bus_managed_route(relation) &&
      !check_atbus_endpoint_available(owner->get_bus_node(), peer_id)) {
    ep->flags_ |= atapp_endpoint::kNotifyOnIdleTimeout;
    // 这里的流程要么有 pending message，要么来自 atapp_endpoint 的调用，后面会补waker。所以这里不用再补waker了
    return;
  }
  // 发送和绑定通知都可能先到。先消费首次建连请求，避免同步回调重复执行。
  if (check_flag(target->flags, flag_t::kDeferredInitialConnect)) {
    set_flag(target->flags, flag_t::kDeferredInitialConnect, false);
    initial = true;
  }
  handle->set_route_dirty(false);
#if !defined(NDEBUG)
  ++test_route_resolutions_;
#endif
  const auto selected = resolve_route(*target, relation, next);
  const bool direct = selected.id == target->current_bus_id;
  atbus_connection_handle_ptr_t peer = target;
  if (!direct) {
    peer = mutable_connection_handle(selected.id, nullptr);
  }
  if (target->proxy_bus_id != (direct ? 0 : selected.id)) {
    auto old = unbind_connection_handle_proxy(*target);
    if (!direct) {
      target->proxy_bus_id = selected.id;
      peer->proxy_for_bus_id.insert(target->current_bus_id);
    }
    set_handle_unready(target);
    release_idle_handle(old, true);
  }

  const auto &node = owner->get_bus_node();
  const auto *bus_ep = node->get_endpoint(selected.id);
  const bool physical = node->get_id() == selected.id || (bus_ep != nullptr && bus_ep->is_available());
  set_flag(target->flags, flag_t::kWaitRouteChange, selected.blocked);
  if (physical && !selected.blocked &&
      (node->get_id() == selected.id || get_available_next_hop(node, target->current_bus_id) == selected.id)) {
    set_handle_ready(target);
    return;
  }
  set_handle_unready(target);
  const bool can_dial = !selected.blocked && !physical && !selected.address.address.empty();
  // 邻居注册可能在数据通道就绪前中断。由待发队列按原期限复查，纯上下游仍等待总线通知。
  const bool registered_peer =
      bus_ep != nullptr && !is_bus_managed_route(relation) && bus_ep != node->get_upstream_endpoint();
  if (can_dial && (initial || (ep != nullptr && ep->get_pending_message_count() != 0))) {
    const auto deadline = node->get_timer_tick() + node->get_conf().first_idle_timeout;
    if (deadline < owner->get_tick_or_sys_time()) {
      // 总线按上次 proc 的时间计算握手期限。等下一轮再拨，不消耗入口或退避。
      set_flag(target->flags, flag_t::kDeferredInitialConnect, initial);
      mark_dirty(target);
      return;
    }
    ensure_connection(peer, selected, deadline);
  }
  if (target->app_handle == handle && !handle->is_closing() && handle->get_endpoint() == ep && !handle->is_ready() &&
      !handle->route_dirty()) {
    schedule_retry(target, peer, can_dial || (!selected.blocked && (physical || registered_peer)));
  }
}

LIBATAPP_MACRO_API void atapp_connector_atbus::on_prepare_send(atapp_connection_handle &handle) {
  auto iter = handles_.find(handle.get_private_data_u64());
  if (iter != handles_.end() && iter->second->app_handle.get() == &handle) {
    // 选路可能同步解绑，从索引中移除当前记录。
    auto target = iter->second;
    refresh_route(target, false);
  }
}

LIBATAPP_MACRO_API void atapp_connector_atbus::on_pending_messages_changed(atapp_endpoint &endpoint) {
  auto iter = handles_.find(endpoint.get_id());
  if (iter == handles_.end()) {
    return;
  }
  auto target = iter->second;
  if (!target->app_handle || target->app_handle->get_endpoint() != &endpoint || get_owner()->is_closing()) {
    return;
  }
  const bool pending = endpoint.get_pending_message_count() != 0;
  // watch 内入队的消息可能在首次选路前就已超时。到期的空闲通知只回收句柄，不能补做首次拨号。
  if (!pending && !target->app_handle->is_ready() && endpoint.get_gc_timepoint() <= app::get_sys_now()) {
    auto handle = target->app_handle;
    handle->close();
    return;
  }
  if (check_flag(target->flags, flag_t::kDeferredInitialConnect)) {
    refresh_route(target, true);
    return;
  }
  if (pending) {
    const auto *ready = endpoint.get_ready_connection_handle();
    if (ready == nullptr || (ready == target->app_handle.get() && ready->route_dirty())) {
      refresh_route(target, false);
    }
    return;
  }
  if (!target->app_handle->is_ready()) {
    endpoint.flags_ |= atapp_endpoint::kNotifyOnIdleTimeout;
    endpoint.add_waker(endpoint.get_gc_timepoint());
  }
}

namespace {
static std::chrono::microseconds retry_interval(const protocol::atbus_configure &conf, uint32_t &level) {
  constexpr auto kStart = std::chrono::seconds(2);
  constexpr auto kMax = std::chrono::seconds(60);
  std::chrono::microseconds interval{};
  std::chrono::microseconds limit{};
  protobuf_to_chrono_set_duration(interval, conf.reconnect_start_interval());
  protobuf_to_chrono_set_duration(limit, conf.reconnect_max_interval());
  if (interval.count() <= 0) {
    interval = kStart;
  }
  if (limit.count() <= 0) {
    limit = kMax;
  }
  interval = (std::min)(interval, limit);
  // 每轮最多增加到上限，避免直接乘以 2^level 时先溢出。达到上限即停止，默认配置最多循环 5 次。
  for (uint32_t i = 0; i < level && interval < limit; ++i) {
    interval += (std::min)(interval, limit - interval);
  }
  if (interval < limit) {
    ++level;
  }
  return interval;
}
}  // namespace

void atapp_connector_atbus::schedule_retry(const atbus_connection_handle_ptr_t &target,
                                           const atbus_connection_handle_ptr_t &peer, bool can_dial) {
  auto *ep = target->app_handle ? target->app_handle->get_endpoint() : nullptr;
  if (ep == nullptr || ep->get_pending_message_count() == 0) {
    return;
  }
  ep->flags_ |= atapp_endpoint::kNotifyOnIdleTimeout;
  if (!can_dial && !check_flag(peer->flags, flag_t::kDialing)) {
    return;
  }
  auto when = peer->reconnect_next_timepoint;
  const auto now = app::get_sys_now();
  if (when <= now) {
    // 握手尚未完成或总线通道还未切换，不得以已过期的期限反复唤醒。
    uint32_t level = 0;
    when = now + retry_interval(get_owner()->get_origin_configure().bus(), level);
  }
  ep->add_waker((std::min)(when, ep->get_next_pending_message_timeout()));
}

void atapp_connector_atbus::ensure_connection(const atbus_connection_handle_ptr_t &peer, const route &selected,
                                              atfw::util::time::time_utility::raw_time_t deadline) {
  const auto &addr = selected.address;
  const auto now = app::get_sys_now();
  if (check_flag(peer->flags, flag_t::kDialing) || peer->reconnect_next_timepoint > now || get_owner()->is_closing() ||
      connecting_.find(addr.address, false) != connecting_.end()) {
    return;
  }
  auto node = get_owner()->get_bus_node();
  if (node == nullptr || node->get_endpoint(peer->current_bus_id) != nullptr) {
    return;
  }

  // 底层可能同步回调。先占用该物理节点的唯一拨号机会，失败也不能回滚期限。
  atfw::util::memory::weak_rc_ptr<atbus_connection_handle_data> weak_peer = peer;
  connecting_.insert_key_value(addr.address, std::make_pair(deadline, weak_peer));
  peer->next_ingress = selected.next_ingress;
  set_flag(peer->flags, flag_t::kDialing, true);
  peer->reconnect_next_timepoint =
      now + retry_interval(get_owner()->get_origin_configure().bus(), peer->reconnect_retry_times);
#if !defined(NDEBUG)
  ++peer->attempts;
#endif
  const int res = [&] {
#ifdef ATBUS_MACRO_AUDP_V1
    if (0 == UTIL_STRFUNC_STRCASE_CMP("audp", addr.scheme.c_str())) {
      atbus::channel::io_stream_udp_connect_options options;
      options.expected_bus_id = peer->current_bus_id;
      atbus::connection::ptr_t pending;
      return node->connect_audp(addr.address, options, pending);
    }
#endif
    return node->connect(addr.address);
  }();
  if (res < 0) {
    auto iter = connecting_.find(addr.address, false);
    if (iter != connecting_.end() && iter->second->second.lock() == peer) {
      // 同步失败后总线仍可能按地址合并请求，直到失效回调。保留地址占位，不阻塞该 ID 的新地址。
      if (res == EN_ATBUS_ERR_NOT_INITED || res == EN_ATBUS_ERR_MALLOC) {
        connecting_.erase(iter);
      } else {
        iter->second->second.reset();
      }
      set_flag(peer->flags, flag_t::kDialing, false);
    }
    FWLOGDEBUG("connect to {:#x} failed: {}", peer->current_bus_id, res);
  }
}

void atapp_connector_atbus::finish_attempt(const atbus::connection *conn) {
  if (conn != nullptr) {
    // 通配地址会被总线改写为回环地址，必须使用提交时的原始地址匹配。
    auto iter = connecting_.find(conn->get_origin_address(), false);
    if (iter != connecting_.end()) {
      finish_attempt(iter);
    }
  }
}

LIBATAPP_MACRO_API void atapp_connector_atbus::tick() {
  if (connecting_.empty()) {
    return;
  }

  // 与总线使用相同的握手期限。查找不调整顺序，每帧只处理到期项，不触碰重连退避。
  const auto now = get_owner()->get_last_tick_time();
  while (!connecting_.empty() && connecting_.front().second->first < now) {
    finish_attempt(connecting_.begin());
  }
}

void atapp_connector_atbus::finish_attempt(const attempt_map_t::iterator &iter) {
  auto peer = iter->second->second.lock();
  connecting_.erase(iter);
  if (peer) {
    set_flag(peer->flags, flag_t::kDialing, false);
    if (!peer->app_handle && peer->proxy_for_bus_id.empty()) {
      release_idle_handle(peer, false);
    } else if (peer->has_topology_deadline() && peer->timer_handle.expired()) {
      // 拓扑宽限期可能在握手期间到期，交回清理定时器处理。
      update_timer(peer, peer->lost_topology_timeout);
    }
  }
}

void atapp_connector_atbus::set_handle_ready(const atbus_connection_handle_ptr_t &handle) {
  if (!check_flag(handle->flags, flag_t::kReady)) {
    set_flag(handle->flags, flag_t::kReady, true);
  }
  if (handle->app_handle && !handle->app_handle->is_closing() && !handle->app_handle->is_ready()) {
    auto *ep = handle->app_handle->get_endpoint();
    if (ep != nullptr) {
      ep->flags_ &= ~atapp_endpoint::kNotifyOnIdleTimeout;
    }
    handle->app_handle->set_ready();
  }
}

void atapp_connector_atbus::set_handle_unready(const atbus_connection_handle_ptr_t &handle) {
  if (check_flag(handle->flags, flag_t::kReady)) {
    set_flag(handle->flags, flag_t::kReady, false);
  }
  if (handle->app_handle && handle->app_handle->is_ready()) {
    handle->app_handle->set_unready();
    auto *ep = handle->app_handle->get_endpoint();
    if (ep != nullptr && !get_owner()->is_closing()) {
      // 断链时就订阅空闲超时通知，下一帧可能只清理过期消息，跳过选路。
      ep->flags_ |= atapp_endpoint::kNotifyOnIdleTimeout;
      ep->reset_gc_timepoint(app::get_sys_now());
      if (ep->get_pending_message_count() == 0) {
        ep->add_waker(ep->get_gc_timepoint());
      }
    }
  }
}

void atapp_connector_atbus::notify_atbus_endpoint_available(const atbus_connection_handle_ptr_t &peer, bool available) {
  // 同一 ID 可以经代理发送自己的消息，同时为其他目标提供直连。这里只传播直连的变化。
  const bool was_available = check_flag(peer->flags, flag_t::kBusEndpointAvailable);
  if (available && was_available) {
    return;
  }
  set_flag(peer->flags, flag_t::kBusEndpointAvailable, available);
  if (available) {
    // 等待 PUT 时只保留物理状态，不能恢复业务路由或重置退避。
    if (is_topology_blocked(peer->current_bus_id)) {
      return;
    }
    peer->reconnect_next_timepoint = {};
    peer->reconnect_retry_times = 0;
    peer->next_ingress = 0;
  } else {
    set_flag(peer->flags, flag_t::kConnectedBeforeDelete, false);
  }
  const auto id = peer->current_bus_id;
  // 只通知依赖这条物理边的业务目标。业务 Ready 变化不再递归传播。
  auto notify = [&](const atbus_connection_handle_ptr_t &target) {
    if (available && (!target->app_handle || !target->app_handle->route_dirty()) &&
        get_available_next_hop(get_owner()->get_bus_node(), target->current_bus_id) == id) {
      set_flag(target->flags, flag_t::kWaitRouteChange, false);
      set_handle_ready(target);
    } else {
      if (!available) {
        set_handle_unready(target);
      }
      mark_dirty(target);
    }
  };
  if (peer->proxy_bus_id == 0) {
    notify(peer);
  }
  // 注册中断没有撤销可用路径。独占代理仍可立即唤醒，多个使用者按各自的重试期限恢复。
  // available为true时由有pendng
  // message的endpoint的重试驱动刷新路由，不要立刻通知和add_waker，否则可能会瞬时大量刷新路由导致性能毛刺。
  if (!available && !was_available && peer->proxy_for_bus_id.size() > 1) {
    return;
  }
  for (auto child : peer->proxy_for_bus_id) {
#if !defined(NDEBUG)
    ++test_proxy_visits_;
#endif
    auto iter = handles_.find(child);
    if (iter != handles_.end() && iter->second->proxy_bus_id == id) {
      notify(iter->second);
    }
  }
}

int atapp_connector_atbus::on_update_endpoint(const atbus::node &node, const atbus::endpoint *ep, int res) {
  if (ep == nullptr || res < 0 || !ep->is_available() || node.get_endpoint(ep->get_id()) != ep) {
    return res;
  }
  auto iter = handles_.find(ep->get_id());
  if (iter != handles_.end()) {
    if (check_flag(iter->second->flags, flag_t::kBusEndpointAvailable)) {
      return res;
    }
    notify_atbus_endpoint_available(iter->second, true);
  }
  // 即使新连接仍在等待 PUT，总线的实际首跳也可能已改变。其他路径需在发送前重新核对。
  // 触发下游尽快刷新状态和计算路由
  invalidate(ep->get_id(), true);
  return res;
}

int atapp_connector_atbus::on_add_endpoint(const atbus::node &n, atbus::endpoint *ep, int res) {
  return on_update_endpoint(n, ep, res);
}

int atapp_connector_atbus::on_remove_endpoint(const atbus::node &n, atbus::endpoint *ep, int res) {
  if (ep == nullptr) {
    return res;
  }
  const auto *current = n.get_endpoint(ep->get_id());
  if (current != nullptr && current != ep) {
    return res;
  }
  auto iter = handles_.find(ep->get_id());
  if (iter != handles_.end()) {
    auto handle = iter->second;
    notify_atbus_endpoint_available(handle, false);
    if (get_owner()->is_closing()) {
      remove_timer(handle);
    }
  }
  return res;
}

void atapp_connector_atbus::on_invalid_connection(const atbus::node &, const atbus::connection *conn, int) {
  finish_attempt(conn);
}

void atapp_connector_atbus::on_new_connection(const atbus::node &node, const atbus::connection *conn) {
  if (conn != nullptr && conn->is_connected()) {
    finish_attempt(conn);
    on_update_endpoint(node, conn->get_binding(), 0);
  }
}

void atapp_connector_atbus::on_close_connection(const atbus::node &node, const atbus::endpoint *ep,
                                                const atbus::connection *conn) {
  // 旧连接回收时也会收到关闭通知。先用总线归一化后的地址排除新握手，再按原始地址清理拨号记录。
  // 这里即便may_have_pending_connection误判，连接失败时 on_invalid_connection 也会调用 finish_attempt
  // 。只是可能会晚一点，没太大影响
  if (ep == nullptr && conn != nullptr && !connecting_.empty() &&
      !node.may_have_pending_connection(conn->get_address().address)) {
    finish_attempt(conn);
  }
}

void atapp_connector_atbus::on_register(const atbus::node &node, const atbus::endpoint *ep,
                                        const atbus::connection *conn, int status) {
  finish_attempt(conn);
  on_update_endpoint(node, ep == nullptr && conn != nullptr ? conn->get_binding() : ep, status);
}

void atapp_connector_atbus::set_handle_lost_topology(const atbus_connection_handle_ptr_t &handle) {
  if (!handle) {
    return;
  }
  handle->touch();
  if (handle->has_topology_deadline()) {
    return;
  }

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

void atapp_connector_atbus::update_timer(const atbus_connection_handle_ptr_t &handle,
                                         atfw::util::time::time_utility::raw_time_t timeout,
                                         const atbus::connection *idle_connection) {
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
  atfw::util::memory::weak_rc_ptr<atbus::connection> idle_ctrl;
  if (idle_connection != nullptr) {
    idle_ctrl = idle_connection->watch();
  }
  std::weak_ptr<atapp_connector_atbus> weak_self(shared_from_this());

  FWLOGDEBUG("atbus node {:#x} set timer for connection handle of bus id {:#x} timeout at {:%F %T}",
             get_owner()->get_app_id(), handle->current_bus_id, timeout);
  int res = get_owner()->add_custom_timer(
      timeout,
      [weak_handle, weak_self, idle_ctrl](time_t /*tick_time*/, const jiffies_timer_t::timer_t &) {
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
        if (h->has_topology_deadline() && sys_now >= deadline) {
          // 同 ID 重建仍须继承物理节点的冷却期限和在途尝试。
          if (h->reconnect_next_timepoint > sys_now) {
            self->update_timer(h, h->reconnect_next_timepoint);
            return;
          }
          if (check_flag(h->flags, flag_t::kDialing)) {
            return;
          }
          FWLOGWARNING("atbus node {:#x} remove connection handle to bus id {:#x} for lost topology timeout",
                       self->get_owner()->get_app_id(), h->current_bus_id);
          if (h->lost_topology_timeout == deadline) {
            self->remove_connection_handle(h);
            return;
          }
        }
        if (h->has_topology_deadline()) {
          self->update_timer(h, h->lost_topology_timeout);
        } else {
          self->release_idle_handle(h, false);
          // 先移除旧索引再触发断连回调。同 ID 的新接入或重新绑定均不属于本次回收。
          auto ctrl = idle_ctrl.lock();
          const auto id = h->current_bus_id;
          if (ctrl && !self->get_owner()->is_closing() && self->handles_.count(id) == 0) {
            const auto &node = self->get_owner()->get_bus_node();
            if (get_idle_proxy_connection(node, id, h->topology_upstream_bus_id) == ctrl.get()) {
              node->disconnect(id);
            }
          }
        }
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

void atapp_connector_atbus::remove_connection_handle(const atbus_connection_handle_ptr_t &handle) {
  // 同一 ID 可能已经重建，只移除调用方持有的句柄。
  auto iter = handles_.find(handle->current_bus_id);
  if (iter == handles_.end() || iter->second != handle) {
    return;
  }
  // 先解除旧绑定再关闭业务句柄，避免关闭回调重入时误清理新绑定。下游按各自的唤醒时间重新选路。
  if (!handle->proxy_for_bus_id.empty()) {
    for (auto id : handle->proxy_for_bus_id) {
      auto downstream = handles_.find(id);
      if (downstream != handles_.end() && downstream->second->proxy_bus_id == handle->current_bus_id) {
        downstream->second->proxy_bus_id = 0;
        set_handle_unready(downstream->second);
        mark_dirty(downstream->second);
      }
    }
    handle->proxy_for_bus_id.clear();
    if (!handle->app_handle) {
      release_idle_handle(handle, true);
      return;
    }
  }
  remove_connection_handle(iter);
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

  set_flag(handle_data->flags, atbus_connection_handle_flags_t::kReady, false);
  {
    auto app_handle = std::move(handle_data->app_handle);
    if (app_handle) {
      app_handle->close();
    }
  }

  release_idle_handle(upstream, true);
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

void atapp_connector_atbus::release_idle_handle(const atbus_connection_handle_ptr_t &proxy, bool disconnect_proxy) {
  if (!proxy || proxy->app_handle || !proxy->proxy_for_bus_id.empty()) {
    return;
  }

  auto iter = handles_.find(proxy->current_bus_id);
  if (iter == handles_.end() || iter->second != proxy) {
    return;
  }

  if (get_owner()->is_closing()) {
    remove_connection_handle(iter);
    return;
  }
  const auto now = app::get_sys_now();
  if (proxy->reconnect_next_timepoint > now) {
    update_timer(proxy, proxy->reconnect_next_timepoint);
    return;
  }
  if (check_flag(proxy->flags, flag_t::kDialing)) {
    return;
  }

  // 最后一个下游解绑时，其他已标脏的目标可能还没有重新选路。给它们留出复用旧连接的时间。
  const auto id = proxy->current_bus_id;
  if (disconnect_proxy && check_flag(proxy->flags, flag_t::kBusEndpointAvailable) &&
      (!proxy->has_topology_deadline() || check_flag(proxy->flags, flag_t::kConnectedBeforeDelete))) {
    const auto *ctrl = get_idle_proxy_connection(get_owner()->get_bus_node(), id, proxy->topology_upstream_bus_id);
    if (ctrl != nullptr) {
      remove_timer(proxy);
      proxy->lost_topology_timeout = {};
      // 解绑时确定断开期限，重载配置不改动已排定的回收。
      update_timer(proxy, now + get_owner()->get_configure_idle_proxy_timeout(), ctrl);
      if (!proxy->timer_handle.expired()) {
        return;
      }
    }
  }
  remove_connection_handle(iter);
}

LIBATAPP_MACRO_NAMESPACE_END
