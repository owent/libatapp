// Copyright 2026 atframework
//
// Created by owent

#include "atframe/connectors/atapp_connector_impl.h"

#include <common/string_oprs.h>

#include <algorithm>
#include <new>
#include <string>
#include <utility>

#include "atframe/atapp.h"
#include "atframe/connectors/atapp_endpoint.h"

LIBATAPP_MACRO_NAMESPACE_BEGIN

LIBATAPP_MACRO_API_SYMBOL_HIDDEN void atapp_connector_bind_helper::unbind(atapp_connection_handle &handle,
                                                                          atapp_connector_impl &connect) {
  bool need_trigger = false;
  if (handle.connector_ == &connect) {
    handle.connector_ = nullptr;
    need_trigger = true;
  }
  connect.handles_.erase(&handle);

  if (need_trigger) {
    // It's safe to recall close after set handle.connector_ = nullptr
    handle.close();

    // child shoud call cleanup() to trigger on_close_connection event
    // This callback must be called at last, because it may destroy handle
    if (!connect.is_destroying_) {
      connect.on_close_connection(handle);
    }
  }
}

LIBATAPP_MACRO_API_SYMBOL_HIDDEN void atapp_connector_bind_helper::bind(atapp_connection_handle &handle,
                                                                        atapp_connector_impl &connect,
                                                                        bool notify_on_drain) {
  if (handle.connector_ == &connect || connect.is_destroying_) {
    return;
  }

  if (nullptr != handle.connector_) {
    unbind(handle, *handle.connector_);
  }

  handle.connector_ = &connect;
  handle.flags_ &= ~static_cast<uint32_t>(atapp_connection_handle::flags_t::kDrainOnRequest);
  if (!notify_on_drain) {
    handle.flags_ |= static_cast<uint32_t>(atapp_connection_handle::flags_t::kDrainOnRequest);
  }
  connect.handles_.insert(&handle);
}

LIBATAPP_MACRO_API_SYMBOL_HIDDEN void atapp_connector_bind_helper::reset_for_retry(
    atapp_connection_handle &handle) noexcept {
  handle.flags_ = 0;
  handle.private_data_u64_ = 0;
}

LIBATAPP_MACRO_API_SYMBOL_HIDDEN void atapp_endpoint_bind_helper::unbind(atapp_connection_handle &handle,
                                                                         atapp_endpoint &endpoint) {
  auto &connections = endpoint.refer_connections_;
  if (connections.erase(&handle) > 0) {
    atapp_endpoint::internal_accessor::touch(endpoint);
    // 只有移走常驻订阅者时才需要检查是否还有其他订阅者。
    if (!handle.drain_on_request() && (endpoint.flags_ & atapp_endpoint::kNotifyOnDrain) != 0 &&
        std::all_of(connections.begin(), connections.end(),
                    [](const atapp_connection_handle *other) { return other->drain_on_request(); })) {
      endpoint.flags_ &= ~atapp_endpoint::kNotifyOnDrain;
    }
    if (connections.empty() && (endpoint.flags_ & atapp_endpoint::kClosing) == 0) {
      // 空闲检查本身触发的解绑已等满 GC 周期，不能再次推迟回收。
      if ((endpoint.flags_ & atapp_endpoint::kRetrying) == 0 || endpoint.gc_timepoint_ > app::get_sys_now()) {
        endpoint.reset_gc_timepoint(endpoint.owner_->get_next_tick_time());
      }
      endpoint.add_waker(endpoint.gc_timepoint_);
    }
  }
  if (handle.endpiont_ == &endpoint) {
    handle.endpiont_ = nullptr;

    // It's safe to recall close after set handle.endpiont_ = nullptr
    handle.close();
  }
}

LIBATAPP_MACRO_API_SYMBOL_HIDDEN void atapp_endpoint_bind_helper::bind(atapp_connection_handle &handle,
                                                                       atapp_endpoint &endpoint) {
  if (handle.endpiont_ == &endpoint || handle.is_closing()) {
    return;
  }

  // 先切换归属。旧端点只摘除关联和安排 GC，不能关闭仍在使用的连接。
  auto *previous = handle.endpiont_;
  atapp_endpoint::internal_accessor::touch(endpoint);
  handle.endpiont_ = &endpoint;
  endpoint.refer_connections_.insert(&handle);
  // 任一句柄绑定成功即满足该端点的重试请求。换绑只清理新端点，解绑不恢复旧请求。
  endpoint.flags_ &= ~atapp_endpoint::kRetryConnectorBinding;
  if (!handle.drain_on_request()) {
    endpoint.flags_ |= atapp_endpoint::kNotifyOnDrain;
  }
  bool wake = handle.is_ready() || (handle.needs_retry_preparation() && !endpoint.pending_message_.empty());
  if (previous != nullptr) {
    // 换绑时检查新端点的队列，不能沿用旧目标的发送许可。
    if (handle.needs_retry_preparation()) {
      handle.set_route_dirty(true);
      wake = !endpoint.pending_message_.empty();
    }
    if (!wake && handle.drain_on_request()) {
      endpoint.flags_ |= atapp_endpoint::kNotifyOnNextSend;
      wake = endpoint.pending_message_.empty();
    }
    unbind(handle, *previous);
  }

  if (wake) {
    endpoint.add_waker(endpoint.get_owner()->get_next_tick_time());
  }
}

LIBATAPP_MACRO_API atapp_connection_handle::atapp_connection_handle()
    : flags_(0), connector_(nullptr), endpiont_(nullptr) {
  private_data_ptr_ = nullptr;
  private_data_u64_ = 0;
  private_data_uptr_ = 0;

  FWLOGDEBUG("atapp handle {} created", reinterpret_cast<const void *>(this));
  // printf("====== Initialize atapp_connection_handle %p\n", this);
}

LIBATAPP_MACRO_API atapp_connection_handle::~atapp_connection_handle() {
  FWLOGDEBUG("atapp handle {} destroying", reinterpret_cast<const void *>(this));

  if (on_destroy_fn_) {
    on_destroy_fn_(*this);
  }

  // printf("====== Destroy atapp_connection_handle %p\n", this);
  close();
}

LIBATAPP_MACRO_API void atapp_connection_handle::close() {
  if (is_closing()) {
    return;
  }
  // printf("====== Visit atapp_connection_handle::close %p\n", this);

  flags_ |= static_cast<uint32_t>(flags_t::kClosing);
  flags_ &= ~static_cast<uint32_t>(flags_t::kReady);

  // Maybe recursive call, check endpiont_ first
  if (nullptr != endpiont_) {
    atapp_endpoint_bind_helper::unbind(*this, *endpiont_);
  }

  // Maybe recursive call, check connector_ first
  // atapp_connector_bind_helper::unbind must be called at last, because it may destroy this object
  if (nullptr != connector_) {
    atapp_connector_bind_helper::unbind(*this, *connector_);
  }
}

LIBATAPP_MACRO_API bool atapp_connection_handle::is_closing() const noexcept {
  return 0 != (flags_ & static_cast<uint32_t>(flags_t::kClosing));
}

LIBATAPP_MACRO_API void atapp_connection_handle::set_ready() noexcept {
  if (is_ready()) {
    return;
  }

  flags_ |= static_cast<uint32_t>(flags_t::kReady);
  flags_ &= ~static_cast<uint32_t>(flags_t::kClosing);

  // 按需准备路由的句柄仅唤醒已有队列，避免共享连接就绪时改排所有空闲端点的 GC。
  if (nullptr != endpiont_ && nullptr != connector_ &&
      // needs_retry_preparation() 判断是为了对未启用重试准备的handle也通过唤醒一次来触发后加入消息的补发
      (!needs_retry_preparation() || endpiont_->get_pending_message_count() != 0)) {
    endpiont_->add_waker(connector_->get_owner()->get_next_tick_time());
  }
}

LIBATAPP_MACRO_API void atapp_connection_handle::set_unready() noexcept {
  if (!is_ready()) {
    return;
  }
  flags_ &= ~static_cast<uint32_t>(flags_t::kReady);

  // 如果endpoint没有可用的connection了，需要按pending的message设置add_waker
  atapp_endpoint *ep = get_endpoint();
  if (ep != nullptr && !ep->has_connection_handle()) {
    if (ep->get_pending_message_count() > 0) {
      ep->add_waker(ep->get_next_pending_message_timeout());
    }
  }
}

LIBATAPP_MACRO_API bool atapp_connection_handle::is_ready() const noexcept {
  return 0 != (flags_ & static_cast<uint32_t>(flags_t::kReady));
}

LIBATAPP_MACRO_API void atapp_connection_handle::set_on_destroy(on_destroy_fn_type fn) {
  on_destroy_fn_ = std::move(fn);
}

LIBATAPP_MACRO_API const atapp_connection_handle::on_destroy_fn_type &atapp_connection_handle::get_on_destroy() const {
  return on_destroy_fn_;
}

LIBATAPP_MACRO_API void atapp_connection_handle::reset_on_destroy() {
  on_destroy_fn_type empty;
  on_destroy_fn_.swap(empty);
}

LIBATAPP_MACRO_API atapp_connector_impl::atapp_connector_impl(app &owner) : owner_(&owner), is_destroying_(false) {}

LIBATAPP_MACRO_API atapp_connector_impl::~atapp_connector_impl() { is_destroying_ = true; }

LIBATAPP_MACRO_API gsl::string_view atapp_connector_impl::name() const noexcept {
  if (auto_demangled_name_) {
    return auto_demangled_name_->get();
  }

#if defined(LIBATFRAME_UTILS_ENABLE_RTTI) && LIBATFRAME_UTILS_ENABLE_RTTI
  auto_demangled_name_.reset(new (std::nothrow) atfw::util::scoped_demangled_name(typeid(*this).name()));
  if (auto_demangled_name_) {
    return auto_demangled_name_->get();
  }
  return "atapp::connector demangle symbol failed";
#else
  return "atapp::connector RTTI Unavailable";
#endif
}

LIBATAPP_MACRO_API void atapp_connector_impl::tick() {}

LIBATAPP_MACRO_API void atapp_connector_impl::reload() {}

LIBATAPP_MACRO_API void atapp_connector_impl::register_protocol(const std::string &protocol_name) {
  std::string lower_name = protocol_name;
  std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(), ::atfw::util::string::tolower<char>);
  support_protocols_.insert(lower_name);
}

LIBATAPP_MACRO_API void atapp_connector_impl::cleanup() {
  while (!handles_.empty()) {
    atapp_connector_bind_helper::unbind(**handles_.begin(), *this);
  }
}

LIBATAPP_MACRO_API bool atapp_connector_impl::support_loopback() const noexcept { return false; }

LIBATAPP_MACRO_API int32_t atapp_connector_impl::on_start_listen(const atbus::channel::channel_address_t &) {
  return EN_ATBUS_ERR_CHANNEL_NOT_SUPPORT;
}

LIBATAPP_MACRO_API int32_t atapp_connector_impl::on_start_connect(const etcd_discovery_node &, atapp_endpoint &,
                                                                  const atbus::channel::channel_address_t &,
                                                                  const atapp_connection_handle::ptr_t &) {
  return EN_ATBUS_ERR_CHANNEL_NOT_SUPPORT;
}

LIBATAPP_MACRO_API int32_t atapp_connector_impl::on_close_connection(atapp_connection_handle &) {
  return EN_ATBUS_ERR_SUCCESS;
}

LIBATAPP_MACRO_API int32_t atapp_connector_impl::on_send_forward_request(atapp_connection_handle *handle, int32_t type,
                                                                         uint64_t *sequence,
                                                                         gsl::span<const unsigned char> data,
                                                                         const atapp::protocol::atapp_metadata *) {
  FWLOGERROR("{} forward data {}(type={}, sequence={}) bytes using handle {} failed, not support", name(), data.size(),
             type, (sequence == nullptr ? 0 : *sequence), reinterpret_cast<const void *>(handle));
  return EN_ATBUS_ERR_CHANNEL_NOT_SUPPORT;
}

LIBATAPP_MACRO_API void atapp_connector_impl::on_receive_forward_response(
    app_id_t direct_source_id, atapp_connection_handle *handle, int32_t type, uint64_t sequence, int32_t error_code,
    gsl::span<const unsigned char> data, const atapp::protocol::atapp_metadata *metadata) {
  // notify app
  app::message_t msg;
  msg.data = data;
  msg.metadata = metadata;
  msg.message_sequence = sequence;
  msg.type = type;

  app::message_sender_t sender;
  sender.direct_source_id = direct_source_id;
  if (nullptr != handle) {
    sender.remote = handle->get_endpoint();
  }
  if (nullptr != sender.remote) {
    sender.id = sender.remote->get_id();
    sender.name = sender.remote->get_name();
  }

  get_owner()->trigger_event_on_forward_response(sender, msg, error_code);
}

LIBATAPP_MACRO_API void atapp_connector_impl::on_discovery_event(etcd_discovery_action_t,
                                                                 const etcd_discovery_node::ptr_t &, bool) {}

LIBATAPP_MACRO_API void atapp_connector_impl::on_pending_messages_changed(atapp_endpoint &) {}

LIBATAPP_MACRO_API void atapp_connector_impl::on_prepare_send(atapp_connection_handle &) {}

LIBATAPP_MACRO_API const atapp_connector_impl::protocol_set_t &atapp_connector_impl::get_support_protocols()
    const noexcept {
  return support_protocols_;
}
LIBATAPP_MACRO_NAMESPACE_END
