// Copyright 2026 atframework
//
// Created by owent

#pragma once

#include <config/atframe_utils_build_feature.h>
#include <config/compiler_features.h>
#include <nostd/nullability.h>

#include <design_pattern/nomovable.h>
#include <design_pattern/noncopyable.h>

#include <time/time_utility.h>

#include <gsl/select-gsl.h>

#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "atframe/atapp_common_types.h"
#include "atframe/atapp_conf.h"
#include "atframe/etcdcli/etcd_discovery.h"

LIBATAPP_MACRO_NAMESPACE_BEGIN
class app;
class atapp_connection_handle;
class atapp_endpoint;

struct atapp_endpoint_bind_helper {
  // This API is used by inner system and will not be exported, do not call it directly
  static LIBATAPP_MACRO_API_SYMBOL_HIDDEN void unbind(atapp_connection_handle &handle, atapp_endpoint &endpoint);
  // This API is used by inner system and will not be exported, do not call it directly
  static LIBATAPP_MACRO_API_SYMBOL_HIDDEN void bind(atapp_connection_handle &handle, atapp_endpoint &endpoint);
};

class atapp_endpoint {
 public:
  using handle_set_t = std::unordered_set<atapp_connection_handle *>;
  using handle_set_iterator = handle_set_t::iterator;
  using handle_set_const_iterator = handle_set_t::const_iterator;
  using ptr_t = std::shared_ptr<atapp_endpoint>;
  using weak_ptr_t = std::weak_ptr<atapp_endpoint>;

  struct pending_message_t {
    atfw::util::time::time_utility::raw_time_t expired_timepoint;
    int32_t type;
    uint64_t message_sequence;
    std::vector<unsigned char> data;
    std::unique_ptr<atapp::protocol::atapp_metadata> metadata;
  };

  class internal_accessor {
   private:
    friend class app;
    friend class atapp_connector_atbus;
    friend class atapp_endpoint;
    friend struct atapp_endpoint_bind_helper;
    static void cancel_waker(atapp_endpoint &endpoint);
    static void close(atapp_endpoint &endpoint);
    static void touch(atapp_endpoint &endpoint) noexcept;
    static bool check_leak(atapp_endpoint &endpoint, bool odd, bool has_downstream);
    static void release_leaked(ptr_t endpoint);
    static void consume_waker(atapp_endpoint &endpoint, atfw::util::time::time_utility::raw_time_t wakeup_time);
    static inline bool is_closing(const atapp_endpoint &endpoint) noexcept { return (endpoint.flags_ & kClosing) != 0; }
    static void defer_replaced_endpoint(atapp_endpoint &endpoint);
    static inline bool is_replaced(const atapp_endpoint &endpoint) noexcept {
      return (endpoint.flags_ & kReplaced) != 0;
    }
#if !defined(NDEBUG)
    static bool is_indexed(const atapp_endpoint &endpoint) noexcept;
#endif
    static inline void refresh_discovery(atapp_endpoint &endpoint, const etcd_discovery_node::ptr_t &discovery,
                                         bool notified, bool route_changed) {
      endpoint.apply_discovery(discovery, notified, route_changed);
    }
    static bool begin_connect(atapp_endpoint &endpoint, atfw::util::time::time_utility::raw_time_t now);
    static void end_connect(atapp_endpoint &endpoint);
    static bool routes_updating(const app &owner) noexcept;
    static void request_connector_binding_retry(atapp_endpoint &endpoint);
  };

  UTIL_DESIGN_PATTERN_NOCOPYABLE(atapp_endpoint)
  UTIL_DESIGN_PATTERN_NOMOVABLE(atapp_endpoint)

 private:
  struct construct_helper_t {};

 public:
  LIBATAPP_MACRO_API atapp_endpoint(app &owner, construct_helper_t &helper);
  static LIBATAPP_MACRO_API ptr_t create(app &owner);
  LIBATAPP_MACRO_API ~atapp_endpoint();

  LIBATAPP_MACRO_API uint64_t get_id() const noexcept;
  LIBATAPP_MACRO_API const std::string &get_name() const noexcept;

  ATFW_UTIL_FORCEINLINE bool has_connection_handle() const noexcept { return !refer_connections_.empty(); }
  LIBATAPP_MACRO_API const etcd_discovery_node::ptr_t &get_discovery() const noexcept;
#if !defined(NDEBUG)
  // 测试可初始化未入索引的独立端点。业务端点的变更由 etcd watch 下发。
  LIBATAPP_MACRO_API void test_update_discovery(const etcd_discovery_node::ptr_t &discovery);
#endif

  LIBATAPP_MACRO_API void add_connection_handle(atapp_connection_handle &handle);
  LIBATAPP_MACRO_API void remove_connection_handle(atapp_connection_handle &handle);
  LIBATAPP_MACRO_API atapp_connection_handle *get_ready_connection_handle() const noexcept;

  LIBATAPP_MACRO_API int32_t push_forward_message(int32_t type, uint64_t &msg_sequence,
                                                  gsl::span<const unsigned char> data,
                                                  const atapp::protocol::atapp_metadata *metadata);

  LIBATAPP_MACRO_API int32_t retry_pending_messages(const atfw::util::time::time_utility::raw_time_t &tick_time,
                                                    int32_t max_count = 0);
  LIBATAPP_MACRO_API void add_waker(atfw::util::time::time_utility::raw_time_t wakeup_time);

  ATFW_UTIL_FORCEINLINE app *get_owner() const noexcept { return owner_; }

  LIBATAPP_MACRO_API size_t get_pending_message_count() const noexcept;
  LIBATAPP_MACRO_API size_t get_pending_message_size() const noexcept;
  // Notify on the next enqueue even if the queue is already nonempty. An enqueue during connect
  // is reported after binding, by the first wake. Also report an empty queue then if no enqueue occurred.
  LIBATAPP_MACRO_API void request_pending_message_notification() noexcept;

  LIBATAPP_MACRO_API atfw::util::time::time_utility::raw_time_t get_gc_timepoint() const noexcept;

  LIBATAPP_MACRO_API atfw::util::time::time_utility::raw_time_t get_next_pending_message_timeout() const noexcept;

 private:
  void reset();
  inline bool is_busy() const noexcept { return (flags_ & (kClosing | kConnecting | kRetrying)) != 0; }
  void reset_gc_timepoint(atfw::util::time::time_utility::raw_time_t now);
  void apply_discovery(const etcd_discovery_node::ptr_t &discovery, bool notified, bool route_changed);
  void notify_pending_messages_changed();
  atapp_connection_handle *prepare_send();
  void cancel_pending_messages();

  void trigger_on_receive_forward_response(atapp_connection_handle *handle, int32_t type, uint64_t sequence,
                                           int32_t error_code, gsl::span<const unsigned char> data,
                                           const atapp::protocol::atapp_metadata *metadata);

 private:
  static constexpr uint32_t kConnecting = 0x01;
  static constexpr uint32_t kClosing = 0x02;
  // 下一次执行完发送要通知pending message changed
  static constexpr uint32_t kNotifyOnNextSend = 0x04;
  // 下一次执行发送前要通知pending message changed
  static constexpr uint32_t kNotifyAfterBind = 0x08;
  static constexpr uint32_t kRetrying = 0x10;
  static constexpr uint32_t kReplaced = 0x20;
  static constexpr uint32_t kCheckEven = 0x40;
  static constexpr uint32_t kCheckOdd = 0x80;
  static constexpr uint32_t kCheckMask = kCheckEven | kCheckOdd;
  // 查询或使用端点也算访问它绑定的 atbus 句柄，无需在发送路径查找 handles_。
  static constexpr uint32_t kCheckHandle = 0x100;
  // 随句柄绑定关系维护，入队通知只消费一次性订阅。
  static constexpr uint32_t kNotifyOnDrain = 0x200;
  static constexpr uint32_t kPreparing = 0x400;
  // 无句柄时，下次补发前用已有 discovery 重新匹配入口。成功绑定任一句柄或队列排空后清除。
  static constexpr uint32_t kRetryConnectorBinding = 0x800;
  // 队列为空且达到 GC 期限时，通知连接器检查未就绪句柄是否可以回收。恢复就绪时取消通知。
  static constexpr uint32_t kNotifyOnIdleTimeout = 0x1000;
  uint16_t flags_ = 0;
  app *ATFW_UTIL_MACRO_NONNULL owner_;
  atfw::util::time::time_utility::raw_time_t nearest_waker_;
  atfw::util::time::time_utility::raw_time_t gc_timepoint_;
  weak_ptr_t watcher_;
  handle_set_t refer_connections_;
  etcd_discovery_node::ptr_t discovery_;
  // 上次成功应用到 bus endpoint 的 discovery 版本, 同版本跳过重复刷新(发送热路径)。
  // etcd 保证同键同版本三元组内容相同, 无需再比较实例
  etcd_data_version discovery_applied_version_;
  // 上次应用时的 app::get_bus_inherited_labels_hash() 值。inherited_labels 运行期可经 reload
  // 改变, 且会影响写入 bus endpoint 的 labels/gateway match_labels 过滤结果; 指纹变化时即使
  // discovery 版本不变也必须重新刷新, 否则旧过滤结果会被无限期保留
  uint64_t discovery_applied_inherited_labels_hash_;

  std::list<pending_message_t> pending_message_;
  size_t pending_message_size_;
#if defined(LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST) && LIBATAPP_ENABLE_CUSTOM_COUNT_FOR_STD_LIST
  size_t pending_message_count_;
#endif
  atfw::util::time::time_utility::raw_time_t next_connect_timepoint_ = std::chrono::system_clock::from_time_t(0);

  friend struct atapp_endpoint_bind_helper;
  friend class atapp_connector_atbus;
};
LIBATAPP_MACRO_NAMESPACE_END
