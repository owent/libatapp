// Copyright 2026 atframework
//
// Created by owent

#include <detail/libatbus_error.h>

#include <atframe/atapp.h>

#include <atframe/connectors/atapp_connector_impl.h>
#include <atframe/connectors/atapp_endpoint.h>

#include <limits>
#include <memory>
#include "atframe/atapp_common_types.h"

#ifdef max
#  undef max
#endif

LIBATAPP_MACRO_NAMESPACE_BEGIN

void atapp_endpoint::internal_accessor::cancel_waker(atapp_endpoint &endpoint) {
  if (endpoint.nearest_waker_ != std::chrono::system_clock::from_time_t(0)) {
    endpoint.owner_->endpoint_waker_.erase(std::make_pair(endpoint.nearest_waker_, &endpoint));
    endpoint.nearest_waker_ = std::chrono::system_clock::from_time_t(0);
  }
}

void atapp_endpoint::internal_accessor::close(atapp_endpoint &endpoint) {
  cancel_waker(endpoint);
  endpoint.reset();
}

void atapp_endpoint::internal_accessor::touch(atapp_endpoint &endpoint) noexcept {
  if ((endpoint.flags_ & (kCheckMask | kCheckHandle)) != 0) {
    endpoint.flags_ &= ~(kCheckMask | kCheckHandle);
  }
}

bool atapp_endpoint::internal_accessor::check_leak(atapp_endpoint &endpoint, bool odd, bool has_downstream) {
  auto &owner = *endpoint.owner_;
  const auto previous = endpoint.flags_ & kCheckMask;
  endpoint.flags_ &= ~kCheckMask;
  const bool pending = !endpoint.pending_message_.empty();
  if (endpoint.is_busy() || (!pending && endpoint.has_connection_handle() && !is_replaced(endpoint))) {
    return false;
  }
  auto wake = pending ? endpoint.get_next_pending_message_timeout() : endpoint.gc_timepoint_;
  if (pending && endpoint.get_ready_connection_handle() != nullptr) {
    wake = (std::min)(wake, owner.get_next_tick_time());
  }
  auto iter = owner.endpoint_waker_.find(std::make_pair(endpoint.nearest_waker_, &endpoint));
  if (iter != owner.endpoint_waker_.end() && iter->second.endpoint.lock().get() == &endpoint &&
      (!pending || endpoint.nearest_waker_ <= wake)) {
    return false;
  }
  // 唤醒记录可能已丢失，不能依赖 nearest_waker_ 去重。由下一次 tick 处理补发、超时和正常 GC。
  if (pending || has_downstream || wake > owner.get_last_tick_time()) {
    if (owner.add_endpoint_waker(wake, endpoint.watcher_, endpoint.nearest_waker_)) {
      endpoint.nearest_waker_ = wake;
    }
    return false;
  }
  // 双索引或重新扫描可能重复访问同一对象，必须匹配上一轮。
  endpoint.flags_ |= odd ? kCheckOdd : kCheckEven;
  return previous == (odd ? kCheckEven : kCheckOdd);
}

void atapp_endpoint::internal_accessor::release_leaked(ptr_t endpoint) {
  auto &owner = *endpoint->owner_;
  FWLOGWARNING("atapp {:#x} release leaked endpoint {:#x}({}), flags={:#x}, gc={:%F %T}, waker={:%F %T}",
               owner.get_app_id(), endpoint->get_id(), endpoint->get_name(), endpoint->flags_, endpoint->gc_timepoint_,
               endpoint->nearest_waker_);
  if ((endpoint->flags_ & kCheckMask) != 0) {
    owner.remove_endpoint(endpoint);
  }
}

void atapp_endpoint::internal_accessor::consume_waker(atapp_endpoint &endpoint,
                                                      atfw::util::time::time_utility::raw_time_t wakeup_time) {
  if (endpoint.nearest_waker_ == wakeup_time) {
    endpoint.nearest_waker_ = std::chrono::system_clock::from_time_t(0);
  }
}

bool atapp_endpoint::internal_accessor::begin_connect(atapp_endpoint &endpoint,
                                                      atfw::util::time::time_utility::raw_time_t now) {
  if ((endpoint.flags_ & (kConnecting | kClosing)) != 0 || now < endpoint.next_connect_timepoint_) {
    return false;
  }
  endpoint.flags_ &= ~(kNotifyOnNextSend | kNotifyAfterBind);
  endpoint.flags_ |= kConnecting;
  return true;
}

void atapp_endpoint::internal_accessor::end_connect(atapp_endpoint &endpoint,
                                                    atfw::util::time::time_utility::raw_time_t retry_at) {
  if (is_closing(endpoint)) {
    return;
  }
  const bool bound = endpoint.has_connection_handle();
  endpoint.flags_ &= ~kConnecting;
  if (!bound) {
    endpoint.flags_ &= ~(kNotifyOnNextSend | kNotifyAfterBind);
  }
  endpoint.next_connect_timepoint_ = bound ? std::chrono::system_clock::from_time_t(0) : retry_at;
}

LIBATAPP_MACRO_API atapp_endpoint::atapp_endpoint(app &owner, construct_helper_t &)
    : owner_(&owner),
      discovery_applied_inherited_labels_hash_(0),
      pending_message_size_(0)
#if defined(LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST) && LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST
      ,
      pending_message_count_(0)
#endif
{
  nearest_waker_ = std::chrono::system_clock::from_time_t(0);
  reset_gc_timepoint(owner.get_last_tick_time());
}

void atapp_endpoint::reset_gc_timepoint(atfw::util::time::time_utility::raw_time_t now) {
  gc_timepoint_ = now;
  const auto &endpoint_gc_timeout = owner_->get_origin_configure().timer().endpoint_gc_timeout();
  if (endpoint_gc_timeout.seconds() < 0) {
    gc_timepoint_ += std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds(60));
  } else {
    gc_timepoint_ += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds(endpoint_gc_timeout.seconds()));
    gc_timepoint_ += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::nanoseconds(endpoint_gc_timeout.nanos()));
  }
}

void atapp_endpoint::internal_accessor::defer_replaced_endpoint(atapp_endpoint &endpoint) {
  touch(endpoint);
  endpoint.flags_ |= kReplaced;
  // 无连接的端点已在等待 GC，保留原有期限。
  if (endpoint.has_connection_handle()) {
    endpoint.reset_gc_timepoint((std::max)(app::get_sys_now(), endpoint.owner_->get_next_tick_time()));
  }
  endpoint.add_waker(endpoint.gc_timepoint_);
}

LIBATAPP_MACRO_API atapp_endpoint::ptr_t atapp_endpoint::create(app &owner) {
  construct_helper_t helper;
  ptr_t ret = std::make_shared<atapp_endpoint>(owner, helper);
  if (ret) {
    ret->watcher_ = ret;

    FWLOGINFO("create atapp endpoint {}", reinterpret_cast<const void *>(ret.get()));
  }
  return ret;
}

LIBATAPP_MACRO_API atapp_endpoint::~atapp_endpoint() {
  FWLOGINFO("destroy atapp endpoint  {:#x}({}) - {}", get_id(), get_name(), reinterpret_cast<const void *>(this));
  reset();
}

void atapp_endpoint::reset() {
  if ((flags_ & kClosing) != 0) {
    return;
  }
  // 移除后仍可能有发送回调持有端点，保持关闭状态，不能再次入队。
  flags_ = kClosing;

  cancel_pending_messages();

  // 关闭一个句柄的回调可能同时释放其他句柄。
  while (!refer_connections_.empty()) {
    atapp_endpoint_bind_helper::unbind(**refer_connections_.begin(), *this);
  }
}

LIBATAPP_MACRO_API void atapp_endpoint::add_connection_handle(atapp_connection_handle &handle) {
  if ((flags_ & kClosing) != 0) {
    return;
  }

  atapp_endpoint_bind_helper::bind(handle, *this);
}

LIBATAPP_MACRO_API void atapp_endpoint::remove_connection_handle(atapp_connection_handle &handle) {
  if ((flags_ & kClosing) != 0) {
    return;
  }

  atapp_endpoint_bind_helper::unbind(handle, *this);
}

LIBATAPP_MACRO_API atapp_connection_handle *atapp_endpoint::get_ready_connection_handle() const noexcept {
  for (handle_set_t::const_iterator iter = refer_connections_.begin(); iter != refer_connections_.end(); ++iter) {
    if (*iter != nullptr && (*iter)->is_ready()) {
      return *iter;
    }
  }

  return nullptr;
}

LIBATAPP_MACRO_API uint64_t atapp_endpoint::get_id() const noexcept {
  if (!discovery_) {
    return 0;
  }

  return discovery_->get_discovery_info().id();
}

LIBATAPP_MACRO_API const std::string &atapp_endpoint::get_name() const noexcept {
  if (!discovery_) {
    return atapp::protocol::atapp_discovery::default_instance().name();
  }

  return discovery_->get_discovery_info().name();
}

LIBATAPP_MACRO_API const etcd_discovery_node::ptr_t &atapp_endpoint::get_discovery() const noexcept {
  return discovery_;
}

bool atapp_endpoint::internal_accessor::is_indexed(const atapp_endpoint &endpoint) noexcept {
  const auto &owner = *endpoint.owner_;
  auto by_id = owner.endpoint_index_by_id_.find(endpoint.get_id());
  if (by_id != owner.endpoint_index_by_id_.end() && by_id->second.get() == &endpoint) {
    return true;
  }
  auto by_name = owner.endpoint_index_by_name_.find(endpoint.get_name());
  return by_name != owner.endpoint_index_by_name_.end() && by_name->second.get() == &endpoint;
}

LIBATAPP_MACRO_API void atapp_endpoint::update_discovery(const etcd_discovery_node::ptr_t &discovery) noexcept {
  if (!discovery_ || !internal_accessor::is_indexed(*this)) {
    apply_discovery(discovery, true);
    return;
  }
  if (!discovery) {
    internal_accessor::defer_replaced_endpoint(*this);
    return;
  }

  owner_->trigger_event_on_discovery_event(etcd_discovery_action_t::kPut, discovery);
}

void atapp_endpoint::apply_discovery(const etcd_discovery_node::ptr_t &discovery, bool notified) noexcept {
  internal_accessor::touch(*this);
  if (notified) {
    flags_ &= ~kReplaced;
  }
  const bool discovery_changed = (discovery != discovery_);
  discovery_ = discovery;

  if (!discovery) {
    discovery_applied_version_ = etcd_data_version();
    discovery_applied_inherited_labels_hash_ = 0;
    return;
  }

  // 服务发现对已有节点的内容变更会原地复用同一实例, 不能按指针相等提前返回;
  // 但 mutable_endpoint 的发送路径每条消息都会走到这里, 稳态下同版本必须 O(1) 跳过。
  // 数据来自 etcd, 内容变化必然推进 revision, 同键的版本三元组不变即内容不变(与实例无关);
  // 无版本(本地构造)的节点保守起见不跳过, 因为无法区分内容是否已变。
  // 跳过条件还必须纳入本端 bus.inherited_labels 的指纹: 下面的刷新结果按它过滤对端
  // labels/gateway match_labels, 而该配置运行期可经 reload 改变; 对端内容不变时 etcd 版本
  // 不再推进, 若只看版本三元组, 旧过滤结果会被无限期保留。指纹由 app 在 apply_configure 时
  // 排序后重算, 这里直接读取缓存值, 每条消息的判断保持 O(1)
  const uint64_t current_inherited_labels_hash = owner_->get_bus_inherited_labels_hash();
  const etcd_data_version &current_version = discovery->get_version();
  const bool has_version =
      0 != current_version.create_revision || 0 != current_version.modify_revision || 0 != current_version.version;
  if (has_version && discovery_applied_version_.create_revision == current_version.create_revision &&
      discovery_applied_version_.modify_revision == current_version.modify_revision &&
      discovery_applied_version_.version == current_version.version &&
      discovery_applied_inherited_labels_hash_ == current_inherited_labels_hash) {
    return;
  }

  // 无版本节点的原地更新由 PUT 或显式 update_discovery 通知。普通发送不能解除冷却。
  if (notified || discovery_changed || has_version ||
      discovery_applied_inherited_labels_hash_ != current_inherited_labels_hash) {
    next_connect_timepoint_ = std::chrono::system_clock::from_time_t(0);
  }

  discovery_applied_version_ = current_version;
  discovery_applied_inherited_labels_hash_ = current_inherited_labels_hash;

  FWLOGINFO("update atapp endpoint {} with {}({})", reinterpret_cast<const void *>(this),
            discovery->get_discovery_info().id(), discovery->get_discovery_info().name());

  if (owner_->get_bus_node() && discovery->get_discovery_info().id() != 0) {
    auto *bus_ep = owner_->get_bus_node()->get_endpoint(discovery->get_discovery_info().id());
    if (bus_ep != nullptr) {
      std::unordered_map<std::string, std::string> labels;
      std::vector<atbus::node::gateway_t> gateways;
      const auto &metadata = discovery->get_discovery_info().metadata();
      std::unordered_set<std::string> inherited_labels_set;
      inherited_labels_set.reserve(static_cast<size_t>(owner_->get_origin_configure().bus().inherited_labels().size()));
      for (const auto &label_k : owner_->get_origin_configure().bus().inherited_labels()) {
        inherited_labels_set.insert(label_k);
        auto iter = metadata.labels().find(label_k);
        if (iter != metadata.labels().end() && !iter->second.empty()) {
          labels[label_k] = iter->second;
        }
      }

      gateways.reserve(static_cast<size_t>(discovery->get_discovery_info().gateways_size()));
      for (const auto &gateway : discovery->get_discovery_info().gateways()) {
        if (gateway.address().empty()) {
          continue;
        }
        gateways.push_back(atbus::node::gateway_t());
        auto &gw = gateways.back();

        gw.address = gateway.address();
        gw.match_scope = gateway.match_scope();
        if (gateway.match_namespaces_size() > 0) {
          gw.match_namespaces.reserve(static_cast<size_t>(gateway.match_namespaces_size()));
          for (const auto &ns : gateway.match_namespaces()) {
            gw.match_namespaces.insert(ns);
          }
        }
        if (gateway.match_hosts_size() > 0) {
          gw.match_hosts.reserve(static_cast<size_t>(gateway.match_hosts_size()));
          for (const auto &host : gateway.match_hosts()) {
            gw.match_hosts.insert(host);
          }
        }
        if (gateway.match_labels_size() > 0) {
          // 与 apply_atbus_configure 保持一致: 只按继承标签过滤, 对端只会用继承标签来匹配
          gw.match_labels.reserve(
              (std::min)(static_cast<size_t>(gateway.match_labels_size()), inherited_labels_set.size()));
          for (const auto &label_kv : gateway.match_labels()) {
            if (inherited_labels_set.find(label_kv.first) != inherited_labels_set.end() && !label_kv.second.empty()) {
              gw.match_labels.emplace(label_kv.first, label_kv.second);
            }
          }
        }
      }

      if (gateways.empty()) {
        // 未配置 gateway 的对端注册时通告的是 listen 地址, 这里按同样的规则合成匹配条件
        gateways.reserve(static_cast<size_t>(discovery->get_discovery_info().listen_size()));
        for (const auto &listen_address : discovery->get_discovery_info().listen()) {
          if (listen_address.empty()) {
            continue;
          }
          gateways.push_back(atbus::node::gateway_t());
          auto &gw = gateways.back();

          gw.address = listen_address;
          gw.match_scope = metadata.scope();
          if (!metadata.namespace_name().empty()) {
            gw.match_namespaces.insert(metadata.namespace_name());
          }
        }
      }

      bus_ep->reload(metadata.scope(), metadata.namespace_name(), labels,
                     gsl::span<const atbus::node::gateway_t>(gateways.data(), gateways.size()));
    }
  }
}

LIBATAPP_MACRO_API int32_t atapp_endpoint::push_forward_message(int32_t type, uint64_t &msg_sequence,
                                                                gsl::span<const unsigned char> data,
                                                                const atapp::protocol::atapp_metadata *metadata) {
  internal_accessor::touch(*this);
  // Closing
  if ((flags_ & kClosing) != 0 || nullptr == owner_) {
    trigger_on_receive_forward_response(get_ready_connection_handle(), type, msg_sequence, EN_ATBUS_ERR_CLOSING, data,
                                        metadata);
    return EN_ATBUS_ERR_CLOSING;
  }

  if (data.empty()) {
    return EN_ATBUS_ERR_SUCCESS;
  }

  if ((flags_ & kReplaced) != 0) {
    reset_gc_timepoint(app::get_sys_now());
  }
  bool first_message = pending_message_.empty();
  do {
    if (!first_message) {
      break;
    }

    atapp_connection_handle *handle = get_ready_connection_handle();
    if (nullptr == handle) {
      break;
    }

    atapp_connector_impl *connector = handle->get_connector();
    if (nullptr == connector) {
      break;
    }

    // 按 ID 或名称发送时，回调可能移除缓存中的最后一个强引用。
    auto keep_alive = watcher_.lock();
    int32_t ret = connector->on_send_forward_request(handle, type, &msg_sequence, data, metadata);
    if (0 != ret) {
      // 连接错误直接走重试流程
      if (EN_ATBUS_ERR_ATNODE_NO_CONNECTION == ret || EN_ATBUS_ERR_ATNODE_INVALID_ID == ret) {
        if ((flags_ & kClosing) == 0) {
          // 直发失败前，连接器回调可能已重入并入队。
          first_message = pending_message_.empty();
          break;
        }
        ret = EN_ATBUS_ERR_CLOSING;
      }
      trigger_on_receive_forward_response(handle, type, msg_sequence, ret, data, metadata);
    }

    return ret;
  } while (false);

  // Failed to add to pending
  int32_t failed_error_code = 0;
  if (nullptr != owner_) {
    uint64_t send_buffer_number = owner_->get_origin_configure().bus().send_buffer_number();
    uint64_t send_buffer_size = owner_->get_origin_configure().bus().send_buffer_size();
    if (send_buffer_number > 0 &&
#if defined(LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST) && LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST
        pending_message_count_ + 1 > send_buffer_number
#else
        pending_message_.size() + 1 > send_buffer_number
#endif
    ) {
      failed_error_code = EN_ATBUS_ERR_BUFF_LIMIT;
    }

    if (send_buffer_size > 0 && pending_message_size_ + data.size() > send_buffer_size) {
      failed_error_code = EN_ATBUS_ERR_BUFF_LIMIT;
    }
  }

  if (failed_error_code != 0) {
    trigger_on_receive_forward_response(get_ready_connection_handle(), type, msg_sequence, failed_error_code, data,
                                        metadata);
    return failed_error_code;
  }

  // Success to add to pending
  pending_message_.emplace_back();
  pending_message_t &msg = pending_message_.back();
  msg.type = type;
  msg.message_sequence = msg_sequence;
  msg.data.resize(data.size());
  msg.expired_timepoint = owner_->get_last_tick_time();
  msg.expired_timepoint += owner_->get_configure_message_timeout();
  memcpy(msg.data.data(), data.data(), data.size());
  if (nullptr != metadata) {
    msg.metadata = gsl::make_unique<atapp::protocol::atapp_metadata>();
    if (msg.metadata) {
      *msg.metadata = *metadata;
    }
  }

  pending_message_size_ += data.size();
#if defined(LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST) && LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST
  ++pending_message_count_;
#endif

  add_waker(msg.expired_timepoint);
  if ((flags_ & (kConnecting | kNotifyOnNextSend)) == (kConnecting | kNotifyOnNextSend)) {
    // 只记录订阅后实际发生的入队，建连前已有的队列不触发通知。
    flags_ |= kNotifyAfterBind;
  } else if ((first_message || (flags_ & kNotifyOnNextSend) != 0) && has_connection_handle()) {
    auto keep_alive = watcher_.lock();
    notify_pending_messages_changed();
  }
  return EN_ATBUS_ERR_SUCCESS;
}

LIBATAPP_MACRO_API int32_t
atapp_endpoint::retry_pending_messages(const atfw::util::time::time_utility::raw_time_t &tick_time, int32_t max_count) {
  internal_accessor::touch(*this);
  int ret = 0;
  // 建连时订阅的连接器还需要在首次入队失败或没有发送时检查空队列。
  if ((flags_ & kRetrying) != 0 || (pending_message_.empty() && (flags_ & kNotifyOnNextSend) == 0)) {
    return ret;
  }

  if (max_count <= 0) {
    max_count = std::numeric_limits<int32_t>::max();
  }

  // 外部回调可以移除端点、关闭连接或再次发送。
  auto keep_alive = watcher_.lock();
  flags_ |= kRetrying;
  auto guard = gsl::finally([this]() { flags_ &= ~kRetrying; });
  // 外层没有继续发送时，首次唤醒补发建连期间延迟的通知。
  if ((flags_ & kNotifyAfterBind) != 0 && !pending_message_.empty() &&
      pending_message_.back().expired_timepoint > tick_time) {
    notify_pending_messages_changed();
  }

  // 整批共用一个消息对象，交换数据缓冲区时不复制消息内容。
  pending_message_t msg;
  auto *handle = get_ready_connection_handle();
  while (!pending_message_.empty()) {
    auto &front = pending_message_.front();
    const bool expired = front.expired_timepoint <= tick_time;
    auto *connector = nullptr != handle ? handle->get_connector() : nullptr;
    if (!expired && (nullptr == connector || max_count <= 0)) {
      break;
    }

    // 先出队并更新统计，避免回调中的 reset 再次取消当前消息。
    msg.type = front.type;
    msg.message_sequence = front.message_sequence;
    msg.data.swap(front.data);
    msg.metadata = std::move(front.metadata);
    pending_message_.pop_front();
    UTIL_LIKELY_IF (pending_message_size_ >= msg.data.size()) {
      pending_message_size_ -= msg.data.size();
    } else {
      pending_message_size_ = 0;
    }
#if defined(LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST) && LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST
    if (pending_message_count_ > 0) {
      --pending_message_count_;
    }
#endif
    int res = EN_ATBUS_ERR_NODE_TIMEOUT;
    if (!expired) {
      --max_count;
      res = connector->on_send_forward_request(handle, msg.type, &msg.message_sequence,
                                               gsl::span<const unsigned char>(msg.data.data(), msg.data.size()),
                                               msg.metadata.get());
    }
    if (0 != res) {
      trigger_on_receive_forward_response(handle, msg.type, msg.message_sequence, res,
                                          gsl::span<const unsigned char>(msg.data.data(), msg.data.size()),
                                          msg.metadata.get());
    }
    ++ret;
    if (handle == nullptr || 0 == refer_connections_.count(handle) || !handle->is_ready()) {
      handle = get_ready_connection_handle();
    }
  }

  if (pending_message_.empty()) {
    pending_message_size_ = 0;
#if defined(LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST) && LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST
    pending_message_count_ = 0;
#endif
    notify_pending_messages_changed();
  }

  // 空队列通知可能重新入队，并在重入 tick 时消耗已有的唤醒记录。
  if (!pending_message_.empty() && nullptr != owner_) {
    auto wake_timepoint = pending_message_.front().expired_timepoint;
    if (max_count <= 0 && nullptr != get_ready_connection_handle()) {
      auto next_tick_time = owner_->get_next_tick_time();
      if (next_tick_time < wake_timepoint) {
        wake_timepoint = next_tick_time;
      }
    }
    add_waker(wake_timepoint);
  }

  return ret;
}

LIBATAPP_MACRO_API void atapp_endpoint::add_waker(atfw::util::time::time_utility::raw_time_t wakeup_time) {
  internal_accessor::touch(*this);
  if ((flags_ & kClosing) != 0) {
    return;
  }
  if (wakeup_time < nearest_waker_ || nearest_waker_ == std::chrono::system_clock::from_time_t(0)) {
    if (nullptr != owner_) {
      if (owner_->add_endpoint_waker(wakeup_time, watcher_, nearest_waker_)) {
        nearest_waker_ = wakeup_time;
        FWLOGDEBUG("atapp {:#x}({}) update waker for {}({:#x}, {}) to {}us later", owner_->get_app_id(),
                   owner_->get_app_name(), reinterpret_cast<const void *>(this), get_id(), get_name(),
                   std::max<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(nearest_waker_ -
                                                                                           get_owner()->get_sys_now())
                                         .count(),
                                     0));
      }
    }
  }
}

LIBATAPP_MACRO_API size_t atapp_endpoint::get_pending_message_count() const noexcept {
#if defined(LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST) && LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST
  return pending_message_count_;
#else
  return pending_message_.size();
#endif
}

LIBATAPP_MACRO_API size_t atapp_endpoint::get_pending_message_size() const noexcept { return pending_message_size_; }

LIBATAPP_MACRO_API void atapp_endpoint::request_pending_message_notification() noexcept {
  if ((flags_ & kClosing) == 0 && ((flags_ & kConnecting) != 0 || !pending_message_.empty())) {
    flags_ |= kNotifyOnNextSend;
  }
}

void atapp_endpoint::notify_pending_messages_changed() {
  // 建连期间的重入发送不能提前消费绑定后的通知。
  if ((flags_ & kConnecting) != 0 || refer_connections_.empty()) {
    return;
  }
  // 先消费本次请求，允许连接器在回调中再次订阅。
  flags_ &= ~(kNotifyOnNextSend | kNotifyAfterBind);
  if (1 == refer_connections_.size()) {
    auto *connector = (*refer_connections_.begin())->get_connector();
    if (connector != nullptr) {
      connector->on_pending_messages_changed(*this);
    }
    return;
  }

  // app 持有连接器。先按实例去重，避免回调关闭句柄时使遍历失效。
  std::unordered_set<atapp_connector_impl *> connectors;
  for (auto *handle : refer_connections_) {
    if (handle->get_connector() != nullptr) {
      connectors.insert(handle->get_connector());
    }
  }
  for (auto *connector : connectors) {
    connector->on_pending_messages_changed(*this);
  }
}

void atapp_endpoint::cancel_pending_messages() {
  if (pending_message_.empty()) {
    return;
  }

  if (nullptr != owner_) {
    FWLOGDEBUG("atapp {:#x}({}) cancel pending message to {}({:#x}, {})", owner_->get_app_id(), owner_->get_app_name(),
               reinterpret_cast<const void *>(this), get_id(), get_name());
  }

  std::list<pending_message_t> pending_messages;
  pending_messages.swap(pending_message_);
  pending_message_size_ = 0;
#if defined(LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST) && LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST
  pending_message_count_ = 0;
#endif

  for (const pending_message_t &msg : pending_messages) {
    trigger_on_receive_forward_response(
        get_ready_connection_handle(), msg.type, msg.message_sequence, EN_ATBUS_ERR_CLOSING,
        gsl::span<const unsigned char>(msg.data.data(), msg.data.size()), msg.metadata.get());
  }
}

LIBATAPP_MACRO_API atfw::util::time::time_utility::raw_time_t atapp_endpoint::get_gc_timepoint() const noexcept {
  return gc_timepoint_;
}

LIBATAPP_MACRO_API atfw::util::time::time_utility::raw_time_t atapp_endpoint::get_next_pending_message_timeout()
    const noexcept {
  if (pending_message_.empty()) {
    return std::chrono::system_clock::from_time_t(0);
  }

  return pending_message_.front().expired_timepoint;
}

void atapp_endpoint::trigger_on_receive_forward_response(atapp_connection_handle *handle, int32_t type,
                                                         uint64_t sequence, int32_t error_code,
                                                         gsl::span<const unsigned char> data,
                                                         const atapp::protocol::atapp_metadata *metadata) {
  atframework::atapp::app *app = get_owner();
  if (nullptr == app) {
    return;
  }

  // 发送回调可能已关闭并释放句柄，此时直接通知应用层。
  if (nullptr != handle && refer_connections_.count(handle) != 0) {
    if (auto *connector = handle->get_connector()) {
      connector->on_receive_forward_response(app->get_id(), handle, type, sequence, error_code, data, metadata);
      return;
    }
  }

  // notify app
  app::message_t msg;
  msg.data = data;
  msg.metadata = metadata;
  msg.message_sequence = sequence;
  msg.type = type;

  app::message_sender_t sender;
  sender.direct_source_id = app->get_id();
  sender.remote = this;
  sender.id = get_id();
  sender.name = get_name();

  app->trigger_event_on_forward_response(sender, msg, error_code);
}

LIBATAPP_MACRO_NAMESPACE_END
