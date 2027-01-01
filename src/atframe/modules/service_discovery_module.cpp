// Copyright 2026 atframework
// Created by yousongyang

#include "atframe/modules/service_discovery_module.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <google/protobuf/util/json_util.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <common/string_oprs.h>
#include <random/random_generator.h>

#include <atframe/atapp.h>
#include <atframe/atapp_conf.h>

#include <atframe/etcdcli/etcd_cluster.h>
#include <atframe/etcdcli/etcd_keepalive.h>
#include <atframe/etcdcli/etcd_watcher.h>
#include <atframe/modules/etcd_module.h>

#include <gsl/util>

#include <algorithm>
#include <list>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(max)
#  undef max
#endif

#if defined(min)
#  undef min
#endif

#define ETCD_MODULE_BY_ID_DIR "by_id"
#define ETCD_MODULE_BY_NAME_DIR "by_name"
#define ETCD_MODULE_TOPOLOGY_DIR "topology"

LIBATAPP_MACRO_NAMESPACE_BEGIN
namespace {

static bool atapp_discovery_equal(const atapp::protocol::atapp_area &l, const atapp::protocol::atapp_area &r) {
  if (l.zone_id() != r.zone_id()) {
    return false;
  }
  if (l.region().size() != r.region().size()) {
    return false;
  }
  if (l.district().size() != r.district().size()) {
    return false;
  }
  if (l.region() != r.region()) {
    return false;
  }
  if (l.district() != r.district()) {
    return false;
  }

  return true;
}

static bool atapp_topology_equal(const atapp::protocol::atapp_topology_info &l,
                                 const atapp::protocol::atapp_topology_info &r) {
  if (l.id() != r.id()) {
    return false;
  }
  if (l.upstream_id() != r.upstream_id()) {
    return false;
  }
  if (l.name() != r.name() || l.pid() != r.pid() || l.hostname() != r.hostname() || l.has_data() != r.has_data() ||
      l.identity() != r.identity() || l.version() != r.version()) {
    return false;
  }

  if (l.data().label().size() != r.data().label().size()) {
    return false;
  }

  for (const auto &kv : l.data().label()) {
    auto it = r.data().label().find(kv.first);
    if (it == r.data().label().end()) {
      return false;
    }
    if (it->second != kv.second) {
      return false;
    }
  }

  return true;
}

static bool topology_update_version(service_discovery_module::topology_storage_t &storage,
                                    const etcd_data_version &new_version, bool upgrade) {
  bool ret = false;
  if (upgrade) {
    if (new_version.create_revision > storage.version.create_revision) {
      storage.version.create_revision = new_version.create_revision;
      storage.version.version = new_version.version;
      ret = true;
    }

    if (new_version.modify_revision > storage.version.modify_revision) {
      storage.version.modify_revision = new_version.modify_revision;
      storage.version.version = new_version.version;
      ret = true;
    }

    if (new_version.version > storage.version.version) {
      storage.version.version = new_version.version;
      ret = true;
    }
  } else {
    storage.version = new_version;
    ret = true;
  }

  return ret;
}
}  // namespace

struct ATFW_UTIL_SYMBOL_LOCAL service_discovery_module::topology_watcher_callback_list_wrapper_t {
  service_discovery_module *ATFW_UTIL_MACRO_NONNULL mod;
  std::weak_ptr<service_discovery_cluster_context> ctx;

  std::recursive_mutex *ATFW_UTIL_MACRO_NULLABLE callback_lock;
  std::list<topology_watcher_list_callback_t> *ATFW_UTIL_MACRO_NULLABLE callbacks;
  int64_t snapshot_index;
  bool has_insert_snapshot_index;

  topology_watcher_callback_list_wrapper_t(
      service_discovery_module &m,
      const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &c, int64_t index);
  topology_watcher_callback_list_wrapper_t(
      service_discovery_module &m,
      const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &c,
      std::recursive_mutex &lock, std::list<topology_watcher_list_callback_t> &cbks, int64_t index);
  ~topology_watcher_callback_list_wrapper_t();
  void operator()(const ::atframework::atapp::etcd_response_header &header,
                  const ::atframework::atapp::etcd_watcher::response_t &body);
};

struct ATFW_UTIL_SYMBOL_LOCAL service_discovery_module::discovery_watcher_callback_list_wrapper_t {
  service_discovery_module *ATFW_UTIL_MACRO_NONNULL mod;
  std::weak_ptr<service_discovery_cluster_context> ctx;

  std::recursive_mutex *ATFW_UTIL_MACRO_NULLABLE callback_lock;
  std::list<discovery_watcher_list_callback_t> *ATFW_UTIL_MACRO_NULLABLE callbacks;
  int64_t snapshot_index;
  bool has_insert_snapshot_index;

  discovery_watcher_callback_list_wrapper_t(
      service_discovery_module &m,
      const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &c, int64_t index);
  discovery_watcher_callback_list_wrapper_t(
      service_discovery_module &m,
      const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &c,
      std::recursive_mutex &lock, std::list<discovery_watcher_list_callback_t> &cbks, int64_t index);
  ~discovery_watcher_callback_list_wrapper_t();
  void operator()(const ::atframework::atapp::etcd_response_header &header,
                  const ::atframework::atapp::etcd_watcher::response_t &body);
};

struct ATFW_UTIL_SYMBOL_LOCAL service_discovery_module::watcher_internal_access_t {
  static void cleanup_old_nodes(service_discovery_module &mod, service_discovery_cluster_context &ctx,
                                etcd_discovery_set::node_by_name_type &old_names,
                                etcd_discovery_set::node_by_id_type &old_ids);
  static void cleanup_old_topology_peers(service_discovery_module &mod, service_discovery_cluster_context &ctx,
                                         std::unordered_map<uint64_t, topology_storage_t> &old_ids);
};

struct ATFW_UTIL_SYMBOL_LOCAL service_discovery_module::service_discovery_cluster_context_data {
  service_discovery_cluster_context_data()
      : last_etcd_event_topology_header_{},
        last_etcd_event_discovery_header_{},
        discovery_watcher_snapshot_index_allocator_(0),
        topology_watcher_snapshot_index_allocator_(0) {
    last_etcd_event_topology_header_.cluster_id = 0;
    last_etcd_event_topology_header_.member_id = 0;
    last_etcd_event_topology_header_.raft_term = 0;
    last_etcd_event_topology_header_.revision = 0;

    last_etcd_event_discovery_header_.cluster_id = 0;
    last_etcd_event_discovery_header_.member_id = 0;
    last_etcd_event_discovery_header_.raft_term = 0;
    last_etcd_event_discovery_header_.revision = 0;
  }

  ::atframework::atapp::etcd_response_header last_etcd_event_topology_header_;
  ::atframework::atapp::etcd_response_header last_etcd_event_discovery_header_;

  std::set<int64_t> discovery_watcher_snapshot_index_;
  int64_t discovery_watcher_snapshot_index_allocator_;
  std::set<int64_t> topology_watcher_snapshot_index_;
  int64_t topology_watcher_snapshot_index_allocator_;
  etcd_watcher::ptr_t internal_topology_watcher_;
  etcd_watcher::ptr_t internal_discovery_watcher_by_name_;
  etcd_watcher::ptr_t internal_discovery_watcher_by_id_;

  std::list<etcd_keepalive::ptr_t> internal_topology_keepalive_actors_;
  std::list<etcd_keepalive::ptr_t> internal_discovery_keepalive_actors_;

  std::list<discovery_watcher_list_callback_t> discovery_watcher_by_id_callbacks_;
  std::list<discovery_watcher_list_callback_t> discovery_watcher_by_name_callbacks_;
  std::list<topology_watcher_list_callback_t> topology_watcher_callbacks_;

  mutable std::recursive_mutex discovery_watcher_callback_lock_;
  mutable std::recursive_mutex topology_watcher_callback_lock_;
};

LIBATAPP_MACRO_API
service_discovery_module::service_discovery_module()
    : discovery_enabled_(true),
      discovery_keepalives_watchers_inited_(false),
      cluster_context_(std::make_shared<service_discovery_cluster_context>()),
      maybe_update_internal_keepalive_topology_value_(true),
      maybe_update_internal_keepalive_discovery_value_(true),
      maybe_update_internal_keepalive_discovery_area_(false),
      maybe_update_internal_keepalive_discovery_metadata_(false),
      tick_interval_(std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds(128))) {
  tick_next_timepoint_ = app::get_sys_now();
}

LIBATAPP_MACRO_API int service_discovery_module::init() {
  int ret = cluster_context_->init(*get_app(), get_app()->get_origin_configure().etcd(), nullptr);
  if (ret < 0) {
    return ret;
  }

  for (const auto &config : get_app()->get_origin_configure().external_discovery()) {
    auto external_cluster_context = std::make_shared<service_discovery_cluster_context>();
    ret = external_cluster_context->init(*get_app(), config, nullptr);
    if (ret < 0) {
      stop();
      return ret;
    }
    if (!external_cluster_context->get_etcd_module().is_etcd_enabled()) {
      continue;
    }
    external_cluster_contexts_.push_back(std::move(external_cluster_context));
  }

  if (!cluster_context_->get_etcd_module().is_etcd_enabled()) {
    return 0;
  }

  ret = init_service_discovery_keepalives_watchers(cluster_context_);
  if (ret < 0) {
    // TODO(yousongyang) init 失败stop不会tick 之后要手动tick 或者变为接管的 init_failed_cleanup 模式
    stop();
    return ret;
  }

  for (const auto &external_cluster_context : external_cluster_contexts_) {
    ret = init_service_discovery_keepalives_watchers(external_cluster_context);
    if (ret < 0) {
      stop();
      return ret;
    }
  }

  // TODO(yousongyang) init_service_discovery_keepalives_watchers 内会等待success事件，可能会比较慢，需要优化成一批等待
  discovery_keepalives_watchers_inited_ = true;

  return 0;
}

LIBATAPP_MACRO_API const char *ATFW_UTIL_MACRO_NONNULL service_discovery_module::name() const {
  return "atapp: service_discovery module";
}

LIBATAPP_MACRO_API service_discovery_module::service_discovery_cluster_context::service_discovery_cluster_context()
    : data_(std::make_shared<service_discovery_cluster_context_data>()) {}

LIBATAPP_MACRO_API int service_discovery_module::stop() {
  int ret = 0;
  // 逆序Stop
  for (auto iter = external_cluster_contexts_.rbegin(); iter != external_cluster_contexts_.rend(); ++iter) {
    int ext_ret = (*iter)->stop();
    if (ext_ret != 0) {
      ret = ext_ret;
    } else {
      (*iter)->reset();
    }
  }
  int ext_ret = cluster_context_->stop();
  if (ext_ret != 0) {
    ret = ext_ret;
  } else {
    cluster_context_->reset();
  }
  discovery_keepalives_watchers_inited_ = false;
  return ret;
}

LIBATAPP_MACRO_API int service_discovery_module::reload() {
  tick_interval_ = std::chrono::duration_cast<std::chrono::system_clock::duration>(
      std::chrono::seconds(get_app()->get_origin_configure().etcd().init().tick_interval().seconds()) +
      std::chrono::nanoseconds(get_app()->get_origin_configure().etcd().init().tick_interval().nanos()));
  if (tick_interval_ < std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds(32))) {
    tick_interval_ = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds(128));
  }

  // TODO(yousongyang) reload 不支持external cluster context的热更新，注意回收lease和错误重试流程
  return cluster_context_->reload(get_app()->get_origin_configure().etcd(), nullptr);
}

LIBATAPP_MACRO_API int service_discovery_module::tick() {
  // Slow down the tick interval of etcd module, it require http request which is very slow compared to atbus
  if (tick_next_timepoint_ >= get_app()->get_last_tick_time()) {
    return 0;
  }
  tick_next_timepoint_ = get_app()->get_last_tick_time() + tick_interval_;

  bool discovery_keepalives_watchers_inited = discovery_keepalives_watchers_inited_;
  {
    cluster_context_->tick();
    if (cluster_context_->get_etcd_module().is_cluster_init() &&
        !cluster_context_->get_etcd_module().is_cluster_closing()) {
      // 初始化过且不是正在关闭状态
      if (discovery_enabled_ && !discovery_keepalives_watchers_inited) {
        init_service_discovery_keepalives_watchers(cluster_context_, false);
        discovery_keepalives_watchers_inited_ = true;
      }
      if (!discovery_enabled_ && discovery_keepalives_watchers_inited) {
        // 不是正在关闭状态但不需要 discovery 了
        cluster_context_->reset_internal_watchers_and_keepalives();
        discovery_keepalives_watchers_inited_ = false;
      }
    }
  }

  for (const auto &external_cluster_context : external_cluster_contexts_) {
    external_cluster_context->tick();
    if (cluster_context_->get_etcd_module().is_cluster_init() &&
        !cluster_context_->get_etcd_module().is_cluster_closing()) {
      // 初始化过且不是正在关闭状态
      if (discovery_enabled_ && !discovery_keepalives_watchers_inited) {
        init_service_discovery_keepalives_watchers(external_cluster_context, false);
        discovery_keepalives_watchers_inited_ = true;
      }
      if (!discovery_enabled_ && discovery_keepalives_watchers_inited) {
        // 不是正在关闭状态但不需要 discovery 了
        external_cluster_context->reset_internal_watchers_and_keepalives();
        discovery_keepalives_watchers_inited_ = false;
      }
    }
  }

  update_keepalive_topology_value();
  if (cluster_context_->get_etcd_module().get_etcd_cluster().check_flag(etcd_cluster::flag_t::kRunning)) {
    update_keepalive_discovery_value();
  }

  return 0;
}

LIBATAPP_MACRO_API int service_discovery_module::timeout() {
  cluster_context_->reset();
  for (const auto &external_cluster_context : external_cluster_contexts_) {
    external_cluster_context->reset();
  }
  return 0;
}

LIBATAPP_MACRO_API bool service_discovery_module::is_discovery_enabled() const {
  return cluster_context_->get_etcd_module().is_etcd_enabled() && discovery_enabled_;
}

LIBATAPP_MACRO_API void service_discovery_module::enable_discovery() {
  if (is_discovery_enabled()) {
    return;
  }
  discovery_enabled_ = true;
}

LIBATAPP_MACRO_API void service_discovery_module::disable_discovery() {
  if (!is_discovery_enabled()) {
    return;
  }
  discovery_enabled_ = false;
}

void service_discovery_module::update_keepalive_topology_value() {
  if (!maybe_update_internal_keepalive_topology_value_) {
    return;
  }
  maybe_update_internal_keepalive_topology_value_ = false;

  atapp_topology_info_ptr_t topology_ptr = atfw::util::memory::make_strong_rc<atapp::protocol::atapp_topology_info>();
  get_app()->pack(*topology_ptr);

  if (last_submitted_topology_data_ && atapp_topology_equal(*topology_ptr, *last_submitted_topology_data_)) {
    return;
  }
  last_submitted_topology_data_ = topology_ptr;

  std::string new_value;
  pack(*topology_ptr, new_value);

  if (new_value != internal_keepalive_topology_value_) {
    internal_keepalive_topology_value_.swap(new_value);

    for (std::list<etcd_keepalive::ptr_t>::iterator iter =
             cluster_context_->data_->internal_topology_keepalive_actors_.begin();
         iter != cluster_context_->data_->internal_topology_keepalive_actors_.end(); ++iter) {
      if (*iter) {
        (*iter)->set_value(internal_keepalive_topology_value_);
      }
    }
    for (const auto &external_cluster_context : external_cluster_contexts_) {
      for (std::list<etcd_keepalive::ptr_t>::iterator iter =
               external_cluster_context->data_->internal_topology_keepalive_actors_.begin();
           iter != external_cluster_context->data_->internal_topology_keepalive_actors_.end(); ++iter) {
        if (*iter) {
          (*iter)->set_value(internal_keepalive_topology_value_);
        }
      }
    }
  }
}

void service_discovery_module::update_keepalive_discovery_value() {
  if (!(maybe_update_internal_keepalive_discovery_value_ || maybe_update_internal_keepalive_discovery_area_ ||
        maybe_update_internal_keepalive_discovery_metadata_)) {
    return;
  }

  std::string new_value;
  node_info_t ni;
  get_app()->pack(ni.node_discovery);

  bool has_changed = maybe_update_internal_keepalive_discovery_value_;
  maybe_update_internal_keepalive_discovery_value_ = false;
  if (maybe_update_internal_keepalive_discovery_area_) {
    if (!atapp_discovery_equal(ni.node_discovery.area(), last_submitted_discovery_data_area_)) {
      has_changed = true;
      last_submitted_discovery_data_area_ = ni.node_discovery.area();
    }
  }
  maybe_update_internal_keepalive_discovery_area_ = false;
  if (maybe_update_internal_keepalive_discovery_metadata_) {
    if (!etcd_discovery_set::metadata_equal_type()(ni.node_discovery.metadata(),
                                                   last_submitted_discovery_data_metadata_)) {
      has_changed = true;
      last_submitted_discovery_data_metadata_ = ni.node_discovery.metadata();
    }
  }
  maybe_update_internal_keepalive_discovery_metadata_ = false;

  if (!has_changed) {
    return;
  }

  pack(ni, new_value);
  if (new_value != internal_keepalive_discovery_value_) {
    internal_keepalive_discovery_value_.swap(new_value);

    for (std::list<etcd_keepalive::ptr_t>::iterator iter =
             cluster_context_->data_->internal_discovery_keepalive_actors_.begin();
         iter != cluster_context_->data_->internal_discovery_keepalive_actors_.end(); ++iter) {
      if (*iter) {
        (*iter)->set_value(internal_keepalive_discovery_value_);
      }
    }
    for (const auto &external_cluster_context : external_cluster_contexts_) {
      for (std::list<etcd_keepalive::ptr_t>::iterator iter =
               external_cluster_context->data_->internal_discovery_keepalive_actors_.begin();
           iter != external_cluster_context->data_->internal_discovery_keepalive_actors_.end(); ++iter) {
        if (*iter) {
          (*iter)->set_value(internal_keepalive_discovery_value_);
        }
      }
    }
  }
}

LIBATAPP_MACRO_API int service_discovery_module::init_service_discovery_keepalives_watchers(
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context,
    bool check_keepalive_actor_start_success) {
  // 先刷新topology数据，后刷新discovery数据，以保证策略路由变化时已获取到最新的topology信息
  update_keepalive_topology_value();
  update_keepalive_discovery_value();

  int ret = 0;

  atframework::atapp::app &app = *get_app();
  if (context->get_etcd_module().get_configure().keepalive().enabled()) {
    int result = init_topology_keepalive(app, context, internal_keepalive_topology_value_);
    if (result < 0) {
      ret = result;
    }
    result = init_discovery_keepalive_by_id(app, context, internal_keepalive_discovery_value_);
    if (result < 0) {
      ret = result;
    }
    result = init_discovery_keepalive_by_name(app, context, internal_keepalive_discovery_value_);
    if (result < 0) {
      ret = result;
    }
  }

  if (context->get_etcd_module().get_configure().watcher().enabled()) {
    int result = add_topology_watcher_callback(app, context, nullptr);
    if (result < 0) {
      ret = result;
    }
    result = add_discovery_watcher_by_id_callback(app, context, nullptr);
    if (result < 0) {
      ret = result;
    }
    result = add_discovery_watcher_by_name_callback(app, context, nullptr);
    if (result < 0) {
      ret = result;
    }
  }

  if (ret == 0 && check_keepalive_actor_start_success && !context->check_keepalive_actor_start_success()) {
    return -1;
  }

  return ret;
}

LIBATAPP_MACRO_API int service_discovery_module::init_discovery_keepalive_by_id(
    atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context,
    std::string &value) {
  atapp::etcd_keepalive::ptr_t actor = add_keepalive_actor(
      app, context, value, get_discovery_by_id_path(app, context->etcd_module_.get_configure_path()));
  if (!actor) {
    LIBATAPP_MACRO_ETCD_CLUSTER_LOG_ERROR(context->etcd_module_.get_etcd_cluster(),
                                          "create etcd_keepalive for by_id index failed.");
    return -1;
  }

  context->data_->internal_discovery_keepalive_actors_.push_back(actor);
  LIBATAPP_MACRO_ETCD_CLUSTER_LOG_INFO(context->etcd_module_.get_etcd_cluster(),
                                       "create etcd_keepalive {} for by_id index {} success",
                                       reinterpret_cast<const void *>(actor.get()),
                                       get_discovery_by_id_path(app, context->etcd_module_.get_configure_path()));
  return 0;
}

LIBATAPP_MACRO_API int service_discovery_module::init_discovery_keepalive_by_name(
    atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context,
    std::string &value) {
  atapp::etcd_keepalive::ptr_t actor = add_keepalive_actor(
      app, context, value, get_discovery_by_name_path(app, context->etcd_module_.get_configure_path()));
  if (!actor) {
    LIBATAPP_MACRO_ETCD_CLUSTER_LOG_ERROR(context->etcd_module_.get_etcd_cluster(),
                                          "create etcd_keepalive for by_name index failed.");
    return -1;
  }

  context->data_->internal_discovery_keepalive_actors_.push_back(actor);
  LIBATAPP_MACRO_ETCD_CLUSTER_LOG_INFO(context->etcd_module_.get_etcd_cluster(),
                                       "create etcd_keepalive {} for by_name index {} success",
                                       reinterpret_cast<const void *>(actor.get()),
                                       get_discovery_by_name_path(app, context->etcd_module_.get_configure_path()));
  return 0;
}

LIBATAPP_MACRO_API int service_discovery_module::init_topology_keepalive(
    atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context,
    std::string &value) {
  atapp::etcd_keepalive::ptr_t actor =
      add_keepalive_actor(app, context, value, get_topology_path(app, context->etcd_module_.get_configure_path()));
  if (!actor) {
    LIBATAPP_MACRO_ETCD_CLUSTER_LOG_ERROR(context->etcd_module_.get_etcd_cluster(),
                                          "create etcd_keepalive for topology index failed.");
    return -1;
  }

  context->data_->internal_topology_keepalive_actors_.push_back(actor);
  LIBATAPP_MACRO_ETCD_CLUSTER_LOG_INFO(
      context->etcd_module_.get_etcd_cluster(), "create etcd_keepalive {} for topology index {} success",
      reinterpret_cast<const void *>(actor.get()), get_topology_path(app, context->etcd_module_.get_configure_path()));
  return 0;
}

LIBATAPP_MACRO_API void service_discovery_module::set_maybe_update_keepalive_topology_value() {
  maybe_update_internal_keepalive_topology_value_ = true;
}

LIBATAPP_MACRO_API void service_discovery_module::set_maybe_update_keepalive_discovery_value() {
  maybe_update_internal_keepalive_discovery_value_ = true;
}

LIBATAPP_MACRO_API void service_discovery_module::set_maybe_update_keepalive_discovery_area() {
  maybe_update_internal_keepalive_discovery_area_ = true;
}

LIBATAPP_MACRO_API void service_discovery_module::set_maybe_update_keepalive_discovery_metadata() {
  maybe_update_internal_keepalive_discovery_metadata_ = true;
}

LIBATAPP_MACRO_API std::string service_discovery_module::get_discovery_by_id_path(atframework::atapp::app &app,
                                                                                  const std::string &path) {
  return LOG_WRAPPER_FWAPI_FORMAT("{}{}/{}-{}", path, ETCD_MODULE_BY_ID_DIR, app.get_app_name(), app.get_id());
}

LIBATAPP_MACRO_API std::string service_discovery_module::get_discovery_by_name_path(atframework::atapp::app &app,
                                                                                    const std::string &path) {
  return LOG_WRAPPER_FWAPI_FORMAT("{}{}/{}-{}", path, ETCD_MODULE_BY_NAME_DIR, app.get_app_name(), app.get_id());
}

LIBATAPP_MACRO_API std::string service_discovery_module::get_topology_path(atframework::atapp::app &app,
                                                                           const std::string &path) {
  return LOG_WRAPPER_FWAPI_FORMAT("{}{}/{}-{}", path, ETCD_MODULE_TOPOLOGY_DIR, app.get_app_name(), app.get_id());
}

LIBATAPP_MACRO_API std::string service_discovery_module::get_discovery_by_id_watcher_path(
    ATFW_EXPLICIT_UNUSED_ATTR atframework::atapp::app &app, const std::string &path) {
  return LOG_WRAPPER_FWAPI_FORMAT("{}{}", path, ETCD_MODULE_BY_ID_DIR);
}

LIBATAPP_MACRO_API std::string service_discovery_module::get_discovery_by_name_watcher_path(
    ATFW_EXPLICIT_UNUSED_ATTR atframework::atapp::app &app, const std::string &path) {
  return LOG_WRAPPER_FWAPI_FORMAT("{}{}", path, ETCD_MODULE_BY_NAME_DIR);
}

LIBATAPP_MACRO_API std::string service_discovery_module::get_topology_watcher_path(
    ATFW_EXPLICIT_UNUSED_ATTR atframework::atapp::app &app, const std::string &path) {
  return LOG_WRAPPER_FWAPI_FORMAT("{}{}", path, ETCD_MODULE_TOPOLOGY_DIR);
}

LIBATAPP_MACRO_API int service_discovery_module::init_discovery_watcher_by_id(
    ATFW_EXPLICIT_UNUSED_ATTR atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context) {
  if (!context->data_->internal_discovery_watcher_by_id_) {
    std::string watch_path =
        LOG_WRAPPER_FWAPI_FORMAT("{}{}", context->etcd_module_.get_configure_path(), ETCD_MODULE_BY_ID_DIR);

    context->data_->internal_discovery_watcher_by_id_ =
        atapp::etcd_watcher::create(context->etcd_module_.get_etcd_cluster(), watch_path, "+1");
    if (!context->data_->internal_discovery_watcher_by_id_) {
      LIBATAPP_MACRO_ETCD_CLUSTER_LOG_ERROR(context->etcd_module_.get_etcd_cluster(),
                                            "create etcd_watcher by_id failed.");
      return EN_ATBUS_ERR_MALLOC;
    }

    context->data_->internal_discovery_watcher_by_id_->set_conf_from_protobuf(
        context->etcd_module_.get_configure().watcher());
    context->etcd_module_.get_etcd_cluster().add_watcher(context->data_->internal_discovery_watcher_by_id_);
    LIBATAPP_MACRO_ETCD_CLUSTER_LOG_INFO(context->etcd_module_.get_etcd_cluster(),
                                         "create etcd_watcher for by_id index {} success", watch_path);

    context->data_->internal_discovery_watcher_by_id_->set_evt_handle(discovery_watcher_callback_list_wrapper_t(
        *app.get_service_discovery_module(), context, context->data_->discovery_watcher_callback_lock_,
        context->data_->discovery_watcher_by_id_callbacks_,
        ++context->data_->discovery_watcher_snapshot_index_allocator_));
  }
  return 0;
}

LIBATAPP_MACRO_API int service_discovery_module::init_discovery_watcher_by_name(
    ATFW_EXPLICIT_UNUSED_ATTR atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context) {
  if (!context->data_->internal_discovery_watcher_by_name_) {
    // generate watch data
    std::string watch_path =
        LOG_WRAPPER_FWAPI_FORMAT("{}{}", context->etcd_module_.get_configure_path(), ETCD_MODULE_BY_NAME_DIR);

    context->data_->internal_discovery_watcher_by_name_ =
        atapp::etcd_watcher::create(context->etcd_module_.get_etcd_cluster(), watch_path, "+1");
    if (!context->data_->internal_discovery_watcher_by_name_) {
      LIBATAPP_MACRO_ETCD_CLUSTER_LOG_ERROR(context->etcd_module_.get_etcd_cluster(),
                                            "create etcd_watcher by_name failed.");
      return EN_ATBUS_ERR_MALLOC;
    }

    context->data_->internal_discovery_watcher_by_name_->set_conf_from_protobuf(
        context->etcd_module_.get_configure().watcher());
    context->etcd_module_.get_etcd_cluster().add_watcher(context->data_->internal_discovery_watcher_by_name_);
    LIBATAPP_MACRO_ETCD_CLUSTER_LOG_INFO(context->etcd_module_.get_etcd_cluster(),
                                         "create etcd_watcher for by_name index {} success", watch_path);

    context->data_->internal_discovery_watcher_by_name_->set_evt_handle(discovery_watcher_callback_list_wrapper_t(
        *app.get_service_discovery_module(), context, context->data_->discovery_watcher_callback_lock_,
        context->data_->discovery_watcher_by_name_callbacks_,
        ++context->data_->discovery_watcher_snapshot_index_allocator_));
  }
  return 0;
}

LIBATAPP_MACRO_API int service_discovery_module::init_topology_watcher(
    ATFW_EXPLICIT_UNUSED_ATTR atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context) {
  if (!context->data_->internal_topology_watcher_) {
    // generate watch data
    std::string watch_path =
        LOG_WRAPPER_FWAPI_FORMAT("{}{}", context->etcd_module_.get_configure_path(), ETCD_MODULE_TOPOLOGY_DIR);

    context->data_->internal_topology_watcher_ =
        atapp::etcd_watcher::create(context->etcd_module_.get_etcd_cluster(), watch_path, "+1");
    if (!context->data_->internal_topology_watcher_) {
      LIBATAPP_MACRO_ETCD_CLUSTER_LOG_ERROR(context->etcd_module_.get_etcd_cluster(),
                                            "create etcd_watcher topology failed.");
      return EN_ATBUS_ERR_MALLOC;
    }

    context->data_->internal_topology_watcher_->set_conf_from_protobuf(context->etcd_module_.get_configure().watcher());
    context->etcd_module_.get_etcd_cluster().add_watcher(context->data_->internal_topology_watcher_);
    LIBATAPP_MACRO_ETCD_CLUSTER_LOG_INFO(context->etcd_module_.get_etcd_cluster(),
                                         "create etcd_watcher for topology index {} success", watch_path);

    context->data_->internal_topology_watcher_->set_evt_handle(topology_watcher_callback_list_wrapper_t(
        *app.get_service_discovery_module(), context, context->data_->topology_watcher_callback_lock_,
        context->data_->topology_watcher_callbacks_, ++context->data_->topology_watcher_snapshot_index_allocator_));
  }
  return 0;
}

LIBATAPP_MACRO_API int service_discovery_module::service_discovery_cluster_context::init(
    atframework::atapp::app &app, const atapp::protocol::atapp_etcd &conf,
    const atapp::protocol::atapp_log *ATFW_UTIL_MACRO_NULLABLE log_conf) {
  return etcd_module_.init(app, conf, log_conf);
}

LIBATAPP_MACRO_API int service_discovery_module::service_discovery_cluster_context::reload(
    const atapp::protocol::atapp_etcd &conf, const atapp::protocol::atapp_log *ATFW_UTIL_MACRO_NULLABLE log_conf) {
  return etcd_module_.reload(conf, log_conf);
}

LIBATAPP_MACRO_API int service_discovery_module::service_discovery_cluster_context::stop() {
  // Close the cluster first. Normal shutdown revokes its lease; upgrade leaves the keys to the lease.
  int result = etcd_module_.stop();
  if (result >= 0) {
    reset_internal_watchers_and_keepalives();
  }
  return result;
}

LIBATAPP_MACRO_API void service_discovery_module::service_discovery_cluster_context::tick() { etcd_module_.tick(); }

LIBATAPP_MACRO_API void service_discovery_module::service_discovery_cluster_context::reset() { etcd_module_.reset(); }

LIBATAPP_MACRO_API etcd_module &service_discovery_module::service_discovery_cluster_context::get_etcd_module() {
  return etcd_module_;
}

LIBATAPP_MACRO_API const etcd_module &service_discovery_module::service_discovery_cluster_context::get_etcd_module()
    const {
  return etcd_module_;
}

LIBATAPP_MACRO_API bool
service_discovery_module::service_discovery_cluster_context::check_keepalive_actor_start_success() {
  const std::list<etcd_keepalive::ptr_t> *keepalive_actors[] = {&data_->internal_discovery_keepalive_actors_,
                                                                &data_->internal_topology_keepalive_actors_};

  return etcd_module_.check_keepalive_actor_start_success(gsl::make_span(keepalive_actors));
}

LIBATAPP_MACRO_API void
service_discovery_module::service_discovery_cluster_context::add_discovery_watcher_by_id_callback(
    const discovery_watcher_list_callback_t &fn) {
  if (fn) {
    std::lock_guard<std::recursive_mutex> lock_guard{data_->discovery_watcher_callback_lock_};
    data_->discovery_watcher_by_id_callbacks_.push_back(fn);
  }
}

LIBATAPP_MACRO_API void
service_discovery_module::service_discovery_cluster_context::add_discovery_watcher_by_name_callback(
    const discovery_watcher_list_callback_t &fn) {
  if (fn) {
    std::lock_guard<std::recursive_mutex> lock_guard{data_->discovery_watcher_callback_lock_};
    data_->discovery_watcher_by_name_callbacks_.push_back(fn);
  }
}

LIBATAPP_MACRO_API void service_discovery_module::service_discovery_cluster_context::add_topology_watcher_callback(
    const topology_watcher_list_callback_t &fn) {
  if (fn) {
    std::lock_guard<std::recursive_mutex> lock_guard{data_->topology_watcher_callback_lock_};
    data_->topology_watcher_callbacks_.push_back(fn);
  }
}

LIBATAPP_MACRO_API int service_discovery_module::add_discovery_watcher_by_id_callback(
    atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context,
    const discovery_watcher_list_callback_t &fn) {
  int ret = init_discovery_watcher_by_id(app, context);
  if (ret < 0) {
    return ret;
  }
  context->add_discovery_watcher_by_id_callback(fn);
  return 0;
}

LIBATAPP_MACRO_API int service_discovery_module::add_discovery_watcher_by_name_callback(
    atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context,
    const discovery_watcher_list_callback_t &fn) {
  int ret = init_discovery_watcher_by_name(app, context);
  if (ret < 0) {
    return ret;
  }
  context->add_discovery_watcher_by_name_callback(fn);
  return 0;
}

LIBATAPP_MACRO_API int service_discovery_module::add_topology_watcher_callback(
    atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context,
    const topology_watcher_list_callback_t &fn) {
  int ret = init_topology_watcher(app, context);
  if (ret < 0) {
    return ret;
  }
  context->add_topology_watcher_callback(fn);
  return 0;
}

LIBATAPP_MACRO_API const ::atframework::atapp::etcd_cluster &service_discovery_module::get_raw_etcd_ctx() const {
  return cluster_context_->get_etcd_module().get_etcd_cluster();
}
LIBATAPP_MACRO_API ::atframework::atapp::etcd_cluster &service_discovery_module::get_raw_etcd_ctx() {
  return cluster_context_->get_etcd_module().get_etcd_cluster();
}

LIBATAPP_MACRO_API const ::atframework::atapp::etcd_response_header &
service_discovery_module::get_last_etcd_event_topology_header() const noexcept {
  return cluster_context_->data_->last_etcd_event_topology_header_;
}

LIBATAPP_MACRO_API const ::atframework::atapp::etcd_response_header &
service_discovery_module::get_last_etcd_event_discovery_header() const noexcept {
  return cluster_context_->data_->last_etcd_event_discovery_header_;
}

LIBATAPP_MACRO_API const atapp::protocol::atapp_etcd &service_discovery_module::get_configure() const {
  return get_app()->get_origin_configure().etcd();
}

LIBATAPP_MACRO_API const std::string &service_discovery_module::get_configure_path() {
  return cluster_context_->get_etcd_module().get_configure_path();
}

LIBATAPP_MACRO_API atapp::etcd_keepalive::ptr_t service_discovery_module::add_keepalive_actor(
    atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context, std::string &val,
    const std::string &node_path) {
  atapp::etcd_keepalive::ptr_t ret;

  if (val.empty()) {
    node_info_t ni;
    app.pack(ni.node_discovery);
    pack(ni, val);
  }

  ret = atapp::etcd_keepalive::create(context->etcd_module_.get_etcd_cluster(), node_path);
  if (!ret) {
    LIBATAPP_MACRO_ETCD_CLUSTER_LOG_ERROR(context->etcd_module_.get_etcd_cluster(), "create etcd_keepalive failed.");
    return ret;
  }

  ret->set_checker(val);
  ret->set_value(val);

  if (!context->etcd_module_.get_etcd_cluster().add_keepalive(ret)) {
    ret.reset();
  }

  return ret;
}

LIBATAPP_MACRO_API atapp::etcd_keepalive::ptr_t service_discovery_module::add_keepalive_actor(
    std::string &val, const std::string &node_path) {
  return add_keepalive_actor(*get_app(), cluster_context_, val, node_path);
}

LIBATAPP_MACRO_API bool service_discovery_module::remove_keepalive_actor(
    ATFW_EXPLICIT_UNUSED_ATTR atframework::atapp::app &app,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context,
    const atapp::etcd_keepalive::ptr_t &keepalive) {
  if (!keepalive) {
    return false;
  }

  return context->etcd_module_.get_etcd_cluster().remove_keepalive(keepalive);
}

LIBATAPP_MACRO_API bool service_discovery_module::remove_keepalive_actor(
    const atapp::etcd_keepalive::ptr_t &keepalive) {
  std::list<etcd_keepalive::ptr_t> *keepalive_actors[] = {
      &cluster_context_->data_->internal_discovery_keepalive_actors_,
      &cluster_context_->data_->internal_topology_keepalive_actors_};

  for (auto *keepalive_actor_list : keepalive_actors) {
    std::list<etcd_keepalive::ptr_t>::iterator internal_iter =
        std::find(keepalive_actor_list->begin(), keepalive_actor_list->end(), keepalive);
    if (internal_iter != keepalive_actor_list->end()) {
      keepalive_actor_list->erase(internal_iter);
    }
  }
  return remove_keepalive_actor(*get_app(), cluster_context_, keepalive);
}

LIBATAPP_MACRO_API service_discovery_module::node_event_callback_handle_t
service_discovery_module::add_on_node_discovery_event(const node_event_callback_t &fn) {
  std::lock_guard<std::recursive_mutex> lock_guard{node_event_lock_};
  if (!fn) {
    return node_event_callbacks_.end();
  }

  return node_event_callbacks_.insert(node_event_callbacks_.end(), fn);
}

LIBATAPP_MACRO_API void service_discovery_module::remove_on_node_event(node_event_callback_handle_t &handle) {
  std::lock_guard<std::recursive_mutex> lock_guard{node_event_lock_};
  if (handle == node_event_callbacks_.end()) {
    return;
  }

  node_event_callbacks_.erase(handle);
  handle = node_event_callbacks_.end();
}

LIBATAPP_MACRO_API service_discovery_module::topology_info_event_callback_handle_t
service_discovery_module::add_on_topology_info_event(const topology_info_event_callback_t &fn) {
  std::lock_guard<std::recursive_mutex> lock_guard{topology_info_event_lock_};
  if (!fn) {
    return topology_info_event_callbacks_.end();
  }

  return topology_info_event_callbacks_.insert(topology_info_event_callbacks_.end(), fn);
}

LIBATAPP_MACRO_API void service_discovery_module::remove_on_topology_info_event(
    topology_info_event_callback_handle_t &handle) {
  std::lock_guard<std::recursive_mutex> lock_guard{topology_info_event_lock_};
  if (handle == topology_info_event_callbacks_.end()) {
    return;
  }

  topology_info_event_callbacks_.erase(handle);
  handle = topology_info_event_callbacks_.end();
}

LIBATAPP_MACRO_API etcd_discovery_set &service_discovery_module::get_global_discovery() noexcept {
  return global_discovery_;
}

LIBATAPP_MACRO_API const etcd_discovery_set &service_discovery_module::get_global_discovery() const noexcept {
  return global_discovery_;
}

LIBATAPP_MACRO_API const std::unordered_map<uint64_t, service_discovery_module::topology_storage_t> &
service_discovery_module::get_topology_info_set() const noexcept {
  return internal_topology_info_set_;
}

LIBATAPP_MACRO_API bool service_discovery_module::has_discovery_snapshot() const noexcept {
  return !cluster_context_->data_->discovery_watcher_snapshot_index_.empty();
}

LIBATAPP_MACRO_API service_discovery_module::discovery_snapshot_event_callback_handle_t
service_discovery_module::add_on_load_discovery_snapshot(const discovery_snapshot_event_callback_t &fn) {
  if (!fn) {
    return discovery_on_load_snapshot_callbacks_.end();
  }

  return discovery_on_load_snapshot_callbacks_.insert(discovery_on_load_snapshot_callbacks_.end(), fn);
}

LIBATAPP_MACRO_API void service_discovery_module::remove_on_load_discovery_snapshot(
    discovery_snapshot_event_callback_handle_t &handle) {
  if (handle == discovery_on_load_snapshot_callbacks_.end()) {
    return;
  }

  discovery_on_load_snapshot_callbacks_.erase(handle);
  handle = discovery_on_load_snapshot_callbacks_.end();
}

LIBATAPP_MACRO_API service_discovery_module::discovery_snapshot_event_callback_handle_t
service_discovery_module::add_on_discovery_snapshot_loaded(const discovery_snapshot_event_callback_t &fn) {
  if (!fn) {
    return discovery_on_snapshot_loaded_callbacks_.end();
  }

  return discovery_on_snapshot_loaded_callbacks_.insert(discovery_on_snapshot_loaded_callbacks_.end(), fn);
}

LIBATAPP_MACRO_API void service_discovery_module::remove_on_discovery_snapshot_loaded(
    discovery_snapshot_event_callback_handle_t &handle) {
  if (handle == discovery_on_snapshot_loaded_callbacks_.end()) {
    return;
  }

  discovery_on_snapshot_loaded_callbacks_.erase(handle);
  handle = discovery_on_snapshot_loaded_callbacks_.end();
}

// TODO(yousongyang): 如果现在要支持多个cluster，状态类接口也需要支持external cluster
// has_discovery_snapshot
// has_topology_snapshot

LIBATAPP_MACRO_API bool service_discovery_module::has_topology_snapshot() const noexcept {
  return !cluster_context_->data_->topology_watcher_snapshot_index_.empty();
}

LIBATAPP_MACRO_API service_discovery_module::topology_snapshot_event_callback_handle_t
service_discovery_module::add_on_load_topology_snapshot(const topology_snapshot_event_callback_t &fn) {
  if (!fn) {
    return topology_on_load_snapshot_callbacks_.end();
  }

  return topology_on_load_snapshot_callbacks_.insert(topology_on_load_snapshot_callbacks_.end(), fn);
}

LIBATAPP_MACRO_API void service_discovery_module::remove_on_load_topology_snapshot(
    topology_snapshot_event_callback_handle_t &handle) {
  if (handle == topology_on_load_snapshot_callbacks_.end()) {
    return;
  }

  topology_on_load_snapshot_callbacks_.erase(handle);
  handle = topology_on_load_snapshot_callbacks_.end();
}

LIBATAPP_MACRO_API service_discovery_module::topology_snapshot_event_callback_handle_t
service_discovery_module::add_on_topology_snapshot_loaded(const topology_snapshot_event_callback_t &fn) {
  if (!fn) {
    return topology_on_snapshot_loaded_callbacks_.end();
  }

  return topology_on_snapshot_loaded_callbacks_.insert(topology_on_snapshot_loaded_callbacks_.end(), fn);
}

LIBATAPP_MACRO_API void service_discovery_module::remove_on_topology_snapshot_loaded(
    topology_snapshot_event_callback_handle_t &handle) {
  if (handle == topology_on_snapshot_loaded_callbacks_.end()) {
    return;
  }

  topology_on_snapshot_loaded_callbacks_.erase(handle);
  handle = topology_on_snapshot_loaded_callbacks_.end();
}

LIBATAPP_MACRO_API etcd_watcher::watch_event_fn_t_ptr
service_discovery_module::create_discovery_watcher_callback_list_wrapper(
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context) {
  return std::make_unique<etcd_watcher::watch_event_fn_t>(discovery_watcher_callback_list_wrapper_t(
      *this, context, ++context->data_->discovery_watcher_snapshot_index_allocator_));
}
LIBATAPP_MACRO_API etcd_watcher::watch_event_fn_t_ptr
service_discovery_module::create_topology_watcher_callback_list_wrapper(
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &context) {
  return std::make_unique<etcd_watcher::watch_event_fn_t>(topology_watcher_callback_list_wrapper_t(
      *this, context, ++context->data_->topology_watcher_snapshot_index_allocator_));
}

bool service_discovery_module::unpack(node_info_t &out, const std::string &path, const std::string &json,
                                      bool reset_data) {
  if (reset_data) {
    out.node_discovery.Clear();
  }

  if (json.empty()) {
    size_t start_idx = 0;
    size_t last_minus = 0;
    for (size_t i = 0; i < path.size(); ++i) {
      if (path[i] == '/' || path[i] == '\\' || path[i] == ' ' || path[i] == '\t' || path[i] == '\r' ||
          path[i] == '\n') {
        start_idx = i + 1;
      } else if (path[i] == '-') {
        last_minus = i;
      }
    }

    // parse id from key if key is a number
    if (start_idx < path.size()) {
      if (last_minus + 1 < path.size() && last_minus >= start_idx) {
        out.node_discovery.set_id(atfw::util::string::to_int<uint64_t>(path.c_str() + last_minus + 1));
        out.node_discovery.set_name(path.substr(start_idx, last_minus - start_idx));
      } else {
        // old mode, only id on last segment
        out.node_discovery.set_id(atfw::util::string::to_int<uint64_t>(&path[start_idx]));
      }
    }
    return false;
  }

  ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::util::JsonParseOptions options;
  options.ignore_unknown_fields = true;

  if (!ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::util::JsonStringToMessage(json, &out.node_discovery, options).ok()) {
    return false;
  }

  return true;
}

void service_discovery_module::pack(const node_info_t &src, std::string &json) {
  ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::util::JsonPrintOptions options;
  options.add_whitespace = false;
  options.always_print_enums_as_ints = true;
  options.preserve_proto_field_names = true;
  options.unquote_int64_if_possible = true;
  if (!ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::util::MessageToJsonString(src.node_discovery, &json, options).ok()) {
    FWLOGERROR("service_discovery_module pack message to json failed");
  }
}

bool service_discovery_module::unpack(topology_info_t &out, const std::string &path, const std::string &json,
                                      bool reset_data) {
  if (reset_data && out.storage.info) {
    out.storage.info->Clear();
  }
  if (!out.storage.info) {
    out.storage.info = atfw::util::memory::make_strong_rc<atapp::protocol::atapp_topology_info>();
  }

  if (json.empty()) {
    size_t start_idx = 0;
    size_t last_minus = 0;
    for (size_t i = 0; i < path.size(); ++i) {
      if (path[i] == '/' || path[i] == '\\' || path[i] == ' ' || path[i] == '\t' || path[i] == '\r' ||
          path[i] == '\n') {
        start_idx = i + 1;
      } else if (path[i] == '-') {
        last_minus = i;
      }
    }

    // parse id from key if key is a number
    if (start_idx < path.size()) {
      if (last_minus + 1 < path.size() && last_minus >= start_idx) {
        out.storage.info->set_id(atfw::util::string::to_int<uint64_t>(path.c_str() + last_minus + 1));
        out.storage.info->set_name(path.substr(start_idx, last_minus - start_idx));
      } else {
        // old mode, only id on last segment
        out.storage.info->set_id(atfw::util::string::to_int<uint64_t>(&path[start_idx]));
      }
    }
    return false;
  }

  ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::util::JsonParseOptions options;
  options.ignore_unknown_fields = true;

  if (!ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::util::JsonStringToMessage(json, out.storage.info.get(), options).ok()) {
    return false;
  }

  return true;
}

void service_discovery_module::pack(const atapp::protocol::atapp_topology_info &src, std::string &json) {
  ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::util::JsonPrintOptions options;
  options.add_whitespace = false;
  options.always_print_enums_as_ints = true;
  options.preserve_proto_field_names = true;
  options.unquote_int64_if_possible = true;
  if (!ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::util::MessageToJsonString(src, &json, options).ok()) {
    FWLOGERROR("service_discovery_module pack message to json failed");
  }
}

namespace {
// TODO(yousongyang): 索引优化
// _collect_old_nodes和_collect_old_topology_peers可以只采集对应的service_discovery_cluster_context的数据
// 加一层按 service_discovery_cluster_context 的索引？避免某些接口全量扫描筛选
static void _collect_old_nodes(service_discovery_module &mod, int64_t revision,
                               etcd_discovery_set::node_by_name_type &old_names,
                               etcd_discovery_set::node_by_id_type &old_ids) {
  old_ids.reserve(mod.get_global_discovery().get_sorted_nodes().size());
  old_names.reserve(mod.get_global_discovery().get_sorted_nodes().size());
  for (const auto &node : mod.get_global_discovery().get_sorted_nodes()) {
    // 其他 watcher 可能已经收到比本次快照更新的注册。
    if (!node || (revision > 0 && node->get_version().modify_revision > revision)) {
      continue;
    }
    if (0 != node->get_discovery_info().id()) {
      old_ids[node->get_discovery_info().id()] = node;
    } else if (!node->get_discovery_info().name().empty()) {
      old_names[node->get_discovery_info().name()] = node;
    }
  }
}

static void _remove_old_node_index(const atapp::protocol::atapp_discovery &node_discovery,
                                   etcd_discovery_set::node_by_name_type &old_names,
                                   etcd_discovery_set::node_by_id_type &old_ids) {
  if (0 != node_discovery.id()) {
    old_ids.erase(node_discovery.id());
  }
  if (!node_discovery.name().empty()) {
    old_names.erase(node_discovery.name());
  }
}
}  // namespace

void service_discovery_module::watcher_internal_access_t::cleanup_old_nodes(
    service_discovery_module &mod, service_discovery_cluster_context &ctx,
    etcd_discovery_set::node_by_name_type &old_names, etcd_discovery_set::node_by_id_type &old_ids) {
  for (auto &node : old_names) {
    if (node.second->get_context_addr() != reinterpret_cast<uintptr_t>(&ctx)) {
      // 只有相同 context 才会进行清理
      continue;
    }
    service_discovery_module::node_info_t evt_node;
    evt_node.action = service_discovery_module::node_action_t::kDelete;
    evt_node.context_addr = reinterpret_cast<uintptr_t>(&ctx);
    node.second->copy_key_to(evt_node.node_discovery);
    mod.update_internal_watcher_event(evt_node, node.second->get_version());
  }

  for (auto &node : old_ids) {
    if (node.second->get_context_addr() != reinterpret_cast<uintptr_t>(&ctx)) {
      // 只有相同 context 才会进行清理
      continue;
    }
    service_discovery_module::node_info_t evt_node;
    evt_node.action = service_discovery_module::node_action_t::kDelete;
    evt_node.context_addr = reinterpret_cast<uintptr_t>(&ctx);
    node.second->copy_key_to(evt_node.node_discovery);
    mod.update_internal_watcher_event(evt_node, node.second->get_version());
  }
}

namespace {
// TODO(yousongyang): 索引优化
// _collect_old_nodes和_collect_old_topology_peers可以只采集对应的service_discovery_cluster_context的数据
// 加一层按 service_discovery_cluster_context 的索引？避免某些接口全量扫描筛选
static void _collect_old_topology_peers(
    service_discovery_module &mod,
    std::unordered_map<uint64_t, service_discovery_module::topology_storage_t> &old_ids) {
  old_ids.reserve(mod.get_topology_info_set().size());
  old_ids = mod.get_topology_info_set();
}

static void _remove_old_topology_peer_index(
    const atapp::protocol::atapp_topology_info &topology_info,
    std::unordered_map<uint64_t, service_discovery_module::topology_storage_t> &old_ids) {
  if (0 != topology_info.id()) {
    old_ids.erase(topology_info.id());
  }
}
}  // namespace

void service_discovery_module::watcher_internal_access_t::cleanup_old_topology_peers(
    service_discovery_module &mod, service_discovery_cluster_context &ctx,
    std::unordered_map<uint64_t, service_discovery_module::topology_storage_t> &old_ids) {
  for (auto &id : old_ids) {
    if (id.second.context_addr != reinterpret_cast<uintptr_t>(&ctx)) {
      // 只有相同 context 才会进行清理
      continue;
    }
    service_discovery_module::topology_info_t evt_node;
    evt_node.action = service_discovery_module::topology_action_t::kDelete;
    evt_node.storage = id.second;
    mod.update_internal_watcher_event(evt_node);
  }
}

service_discovery_module::discovery_watcher_callback_list_wrapper_t::discovery_watcher_callback_list_wrapper_t(
    service_discovery_module &m,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &c, int64_t index)
    : mod(&m),
      ctx(c),
      callback_lock(nullptr),
      callbacks(nullptr),
      snapshot_index(index),
      has_insert_snapshot_index(false) {}

service_discovery_module::discovery_watcher_callback_list_wrapper_t::discovery_watcher_callback_list_wrapper_t(
    service_discovery_module &m,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &c,
    std::recursive_mutex &lock, std::list<discovery_watcher_list_callback_t> &cbks, int64_t index)
    : mod(&m),
      ctx(c),
      callback_lock(&lock),
      callbacks(&cbks),
      snapshot_index(index),
      has_insert_snapshot_index(false) {}

service_discovery_module::discovery_watcher_callback_list_wrapper_t::~discovery_watcher_callback_list_wrapper_t() {
  auto ctx_locked = ctx.lock();
  if (ctx_locked && 0 != snapshot_index && has_insert_snapshot_index) {
    ctx_locked->data_->discovery_watcher_snapshot_index_.erase(snapshot_index);
  }
}

void service_discovery_module::discovery_watcher_callback_list_wrapper_t::operator()(
    const ::atframework::atapp::etcd_response_header &header,
    const ::atframework::atapp::etcd_watcher::response_t &body) {
  if (nullptr == mod) {
    return;
  }
  auto ctx_locked = ctx.lock();
  if (ctx_locked == nullptr) {
    return;
  }
  ctx_locked->data_->last_etcd_event_discovery_header_ = header;

  // 同一 watch 响应中的重叠子树只处理一次，嵌套通知并入最外层。
  std::vector<uint64_t> routes;
  auto *owner = mod->get_app();
  if (owner != nullptr && owner->route_changes_ == nullptr) {
    owner->route_changes_ = &routes;
  }
  auto flush = gsl::finally([&] {
    if (owner != nullptr && owner->route_changes_ == &routes) {
      owner->flush_route_changes();
    }
  });

  bool enable_snapshot = body.snapshot && 0 != snapshot_index;
  if (enable_snapshot) {
    if (!has_insert_snapshot_index) {
      ctx_locked->data_->discovery_watcher_snapshot_index_.insert(snapshot_index);
      has_insert_snapshot_index = true;
    }

    // We just accept the earliest watcher as snapshot notifier.
    // So just enable by_id or by_name when initializing and they will has the smallest index.
    if (!ctx_locked->data_->discovery_watcher_snapshot_index_.empty() &&
        *ctx_locked->data_->discovery_watcher_snapshot_index_.begin() != snapshot_index) {
      enable_snapshot = false;
    }
  }

  etcd_discovery_set::node_by_name_type old_names;
  etcd_discovery_set::node_by_id_type old_ids;
  if (enable_snapshot) {
    _collect_old_nodes(*mod, header.revision, old_names, old_ids);

    for (auto iter = mod->discovery_on_load_snapshot_callbacks_.begin();
         iter != mod->discovery_on_load_snapshot_callbacks_.end();) {
      auto copy_iter = iter;
      ++iter;
      if (*copy_iter) {
        (*copy_iter)(*mod);
      }
    }
  }

  // decode data
  for (size_t i = 0; i < body.events.size(); ++i) {
    const ::atframework::atapp::etcd_watcher::event_t &evt_data = body.events[i];
    node_info_t node;
    node.context_addr = reinterpret_cast<uintptr_t>(ctx_locked.get());
    etcd_discovery_node::node_version current_node_version;

    unpack(node, evt_data.kv.key.empty() ? evt_data.prev_kv.key : evt_data.kv.key,
           evt_data.kv.value.empty() ? evt_data.prev_kv.value : evt_data.kv.value, true);
    current_node_version.create_revision = std::max(evt_data.prev_kv.create_revision, evt_data.kv.create_revision);
    current_node_version.modify_revision = std::max(evt_data.prev_kv.mod_revision, evt_data.kv.mod_revision);
    current_node_version.version = std::max(evt_data.prev_kv.version, evt_data.kv.version);

    if (node.node_discovery.id() == 0 && node.node_discovery.name().empty()) {
      continue;
    }

    if (enable_snapshot) {
      _remove_old_node_index(node.node_discovery, old_names, old_ids);
    }

    if (evt_data.evt_type == ::atframework::atapp::etcd_watch_event::kDelete) {
      node.action = node_action_t::kDelete;
    } else {
      node.action = node_action_t::kPut;
    }

    mod->update_internal_watcher_event(node, current_node_version);

    if (nullptr == callbacks || nullptr == callback_lock) {
      continue;
    }

    std::lock_guard<std::recursive_mutex> lock_guard{*callback_lock};
    if (callbacks->empty()) {
      continue;
    }

    discovery_watcher_sender_list_t sender(*mod, header, body, evt_data, node);
    for (std::list<discovery_watcher_list_callback_t>::iterator iter = callbacks->begin(); iter != callbacks->end();
         ++iter) {
      if (*iter) {
        (*iter)(std::ref(sender));
      }
    }
  }

  // cleanup old nodes when receive snapshot response
  if (enable_snapshot) {
    service_discovery_module::watcher_internal_access_t::cleanup_old_nodes(*mod, *ctx_locked, old_names, old_ids);

    for (auto iter = mod->discovery_on_snapshot_loaded_callbacks_.begin();
         iter != mod->discovery_on_snapshot_loaded_callbacks_.end();) {
      auto copy_iter = iter;
      ++iter;
      if (*copy_iter) {
        (*copy_iter)(*mod);
      }
    }
  }
}

service_discovery_module::topology_watcher_callback_list_wrapper_t::topology_watcher_callback_list_wrapper_t(
    service_discovery_module &m,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &c, int64_t index)
    : mod(&m),
      ctx(c),
      callback_lock(nullptr),
      callbacks(nullptr),
      snapshot_index(index),
      has_insert_snapshot_index(false) {}

service_discovery_module::topology_watcher_callback_list_wrapper_t::topology_watcher_callback_list_wrapper_t(
    service_discovery_module &m,
    const ::atfw::util::nostd::nonnull<std::shared_ptr<service_discovery_cluster_context>> &c,
    std::recursive_mutex &lock, std::list<topology_watcher_list_callback_t> &cbks, int64_t index)
    : mod(&m),
      ctx(c),
      callback_lock(&lock),
      callbacks(&cbks),
      snapshot_index(index),
      has_insert_snapshot_index(false) {}

service_discovery_module::topology_watcher_callback_list_wrapper_t::~topology_watcher_callback_list_wrapper_t() {
  auto ctx_locked = ctx.lock();
  if (ctx_locked && 0 != snapshot_index && has_insert_snapshot_index) {
    ctx_locked->data_->topology_watcher_snapshot_index_.erase(snapshot_index);
  }
}

void service_discovery_module::topology_watcher_callback_list_wrapper_t::operator()(
    const ::atframework::atapp::etcd_response_header &header,
    const ::atframework::atapp::etcd_watcher::response_t &body) {
  if (nullptr == mod) {
    return;
  }
  auto ctx_locked = ctx.lock();
  if (ctx_locked == nullptr) {
    return;
  }
  ctx_locked->data_->last_etcd_event_topology_header_ = header;

  // 同一 watch 响应中的重叠子树只处理一次，嵌套通知并入最外层。
  std::vector<uint64_t> routes;
  auto *owner = mod->get_app();
  if (owner != nullptr && owner->route_changes_ == nullptr) {
    owner->route_changes_ = &routes;
  }
  auto flush = gsl::finally([&] {
    if (owner != nullptr && owner->route_changes_ == &routes) {
      owner->flush_route_changes();
    }
  });

  bool enable_snapshot = body.snapshot && 0 != snapshot_index;
  if (enable_snapshot) {
    if (!has_insert_snapshot_index) {
      ctx_locked->data_->topology_watcher_snapshot_index_.insert(snapshot_index);
      has_insert_snapshot_index = true;
    }

    // We just accept the earliest watcher as snapshot notifier.
    // So just enable by_id or by_name when initializing and they will has the smallest index.
    if (!ctx_locked->data_->topology_watcher_snapshot_index_.empty() &&
        *ctx_locked->data_->topology_watcher_snapshot_index_.begin() != snapshot_index) {
      enable_snapshot = false;
    }
  }

  std::unordered_map<uint64_t, topology_storage_t> old_ids;
  if (enable_snapshot) {
    _collect_old_topology_peers(*mod, old_ids);

    for (auto iter = mod->topology_on_load_snapshot_callbacks_.begin();
         iter != mod->topology_on_load_snapshot_callbacks_.end();) {
      auto copy_iter = iter;
      ++iter;
      if (*copy_iter) {
        (*copy_iter)(*mod);
      }
    }
  }

  // decode data
  for (size_t i = 0; i < body.events.size(); ++i) {
    const ::atframework::atapp::etcd_watcher::event_t &evt_data = body.events[i];
    topology_info_t topology_info;
    topology_info.storage.context_addr = reinterpret_cast<uintptr_t>(ctx_locked.get());

    unpack(topology_info, evt_data.kv.key.empty() ? evt_data.prev_kv.key : evt_data.kv.key,
           evt_data.kv.value.empty() ? evt_data.prev_kv.value : evt_data.kv.value, true);
    topology_info.storage.version.create_revision =
        std::max(evt_data.prev_kv.create_revision, evt_data.kv.create_revision);
    topology_info.storage.version.modify_revision = std::max(evt_data.prev_kv.mod_revision, evt_data.kv.mod_revision);
    topology_info.storage.version.version = std::max(evt_data.prev_kv.version, evt_data.kv.version);

    if (!topology_info.storage.info || topology_info.storage.info->id() == 0) {
      continue;
    }

    if (enable_snapshot) {
      _remove_old_topology_peer_index(*topology_info.storage.info, old_ids);
    }
    topology_info.action = evt_data.evt_type;

    mod->update_internal_watcher_event(topology_info);

    if (nullptr == callbacks || nullptr == callback_lock) {
      continue;
    }

    std::lock_guard<std::recursive_mutex> lock_guard{*callback_lock};
    if (callbacks->empty()) {
      continue;
    }

    topology_watcher_sender_list_t sender(*mod, header, body, evt_data, topology_info);
    for (std::list<topology_watcher_list_callback_t>::iterator iter = callbacks->begin(); iter != callbacks->end();
         ++iter) {
      if (*iter) {
        (*iter)(std::ref(sender));
      }
    }
  }

  // cleanup old nodes when receive snapshot response
  if (enable_snapshot) {
    service_discovery_module::watcher_internal_access_t::cleanup_old_topology_peers(*mod, *ctx_locked, old_ids);
  }

  // 等本批 PUT、DELETE 和快照清理全部完成，再重试冲突边。路由失效仍由外层统一提交。
  if (owner != nullptr) {
    owner->retry_pending_topology();
  }

  if (enable_snapshot) {
    for (auto iter = mod->topology_on_snapshot_loaded_callbacks_.begin();
         iter != mod->topology_on_snapshot_loaded_callbacks_.end();) {
      auto copy_iter = iter;
      ++iter;
      if (*copy_iter) {
        (*copy_iter)(*mod);
      }
    }
  }
}

namespace {
// discovery 对象会被原地覆盖，须在 copy_from 之前比较所有参与选路的字段。
static bool same_route_inputs(const protocol::atapp_discovery &a, const protocol::atapp_discovery &b,
                              const protocol::atbus_configure &bus) {
  if (a.id() != b.id() || a.name() != b.name() || a.identity() != b.identity() || a.pid() != b.pid() ||
      a.hostname() != b.hostname() || a.listen_size() != b.listen_size() || a.gateways_size() != b.gateways_size() ||
      a.metadata().scope() != b.metadata().scope() || a.metadata().namespace_name() != b.metadata().namespace_name()) {
    return false;
  }
  // 与端点写入总线的标签保持一致。其他元数据仍更新缓存和订阅者，无需遍历路由子树。
  const auto label = [](const protocol::atapp_metadata &metadata, const std::string &key) {
    auto iter = metadata.labels().find(key);
    return iter == metadata.labels().end() ? gsl::string_view{} : gsl::string_view{iter->second};
  };
  for (const auto &key : bus.inherited_labels()) {
    if (label(a.metadata(), key) != label(b.metadata(), key)) {
      return false;
    }
  }
  for (int i = 0; i < a.listen_size(); ++i) {
    if (a.listen(i) != b.listen(i)) {
      return false;
    }
  }
  for (int i = 0; i < a.gateways_size(); ++i) {
    if (!protobuf_equal(a.gateways(i), b.gateways(i))) {
      return false;
    }
  }
  return true;
}
}  // namespace

bool service_discovery_module::update_internal_watcher_event(node_info_t &node,
                                                             const etcd_discovery_node::node_version &version) {
  etcd_discovery_node::ptr_t local_cache_by_id = global_discovery_.get_node_by_id(node.node_discovery.id());
  etcd_discovery_node::ptr_t local_cache_by_name = global_discovery_.get_node_by_name(node.node_discovery.name());
  etcd_discovery_node::ptr_t new_inst;

  // by_id 和 by_name 的通知可能交错。只比较同一 context 的 revision，兼容无版本数据。
  auto stale = [&](const etcd_discovery_node::ptr_t &cached) {
    return cached && cached->get_context_addr() == node.context_addr && version.modify_revision > 0 &&
           version.modify_revision < cached->get_version().modify_revision;
  };
  if (node.action == node_action_t::kDelete && node.node_discovery.id() != 0 && !local_cache_by_id) {
    // 同名新实例已替换旧注册，旧端点仍按原 ID 等待自己的 DELETE。
    auto *ep = get_app()->get_endpoint(node.node_discovery.id());
    if (ep != nullptr && ep->get_discovery() && ep->get_discovery()->get_context_addr() == node.context_addr &&
        (node.node_discovery.name().empty() || ep->get_name() == node.node_discovery.name()) &&
        !stale(ep->get_discovery())) {
      get_app()->remove_endpoint(node.node_discovery.id());
    }
    return false;
  }
  if (stale(local_cache_by_id) || (local_cache_by_id != local_cache_by_name && stale(local_cache_by_name))) {
    return false;
  }

  bool has_event = false;
  bool route_changed = true;

  if ATFW_UTIL_LIKELY_CONDITION (local_cache_by_id == local_cache_by_name) {
    if (node_action_t::kDelete == node.action) {
      if (local_cache_by_id) {
        if (local_cache_by_id->get_context_addr() != node.context_addr) {
          // 只有相同 context 才进行处理
          LIBATAPP_MACRO_ETCD_CLUSTER_LOG_WARNING(
              cluster_context_->etcd_module_.get_etcd_cluster(),
              "try to delete node with same id but different context, ignore it. node id: {}, node name: {}, node "
              "context: {}, local cache context: {}",
              node.node_discovery.id(), node.node_discovery.name().c_str(),
              reinterpret_cast<void *>(node.context_addr),                       // NOLINT(performance-no-int-to-ptr)
              reinterpret_cast<void *>(local_cache_by_id->get_context_addr()));  // NOLINT(performance-no-int-to-ptr)
          return false;
        }
        local_cache_by_id->update_version(version, true);
        global_discovery_.remove_node(local_cache_by_id);

        has_event = true;
      }
    } else {
      if (local_cache_by_id) {
        if (local_cache_by_id->get_context_addr() != node.context_addr) {
          // 只有相同 context 才进行处理
          LIBATAPP_MACRO_ETCD_CLUSTER_LOG_WARNING(
              cluster_context_->etcd_module_.get_etcd_cluster(),
              "try to update node with same id but different context, ignore it. node id: {}, node name: {}, node "
              "context: {}, local cache context: {}",
              node.node_discovery.id(), node.node_discovery.name().c_str(),
              reinterpret_cast<void *>(node.context_addr),                       // NOLINT(performance-no-int-to-ptr)
              reinterpret_cast<void *>(local_cache_by_id->get_context_addr()));  // NOLINT(performance-no-int-to-ptr)
          return false;
        }
        if (protobuf_equal(local_cache_by_id->get_discovery_info(), node.node_discovery)) {
          local_cache_by_id->update_version(version, true);
          return false;
        }
      }

      if (local_cache_by_id) {
        route_changed = !same_route_inputs(local_cache_by_id->get_discovery_info(), node.node_discovery,
                                           get_app()->get_origin_configure().bus());
        new_inst = local_cache_by_id;
      } else {
        new_inst = atfw::util::memory::make_strong_rc<etcd_discovery_node>();
      }

      new_inst->copy_from(node.node_discovery, version, node.context_addr);
      global_discovery_.add_node(new_inst);

      has_event = true;
    }
  } else {
    // 不同 context 可能使用相同的 ID 或名称，先注册的节点仍归原 context 管理。
    if ((local_cache_by_id && local_cache_by_id->get_context_addr() != node.context_addr) ||
        (local_cache_by_name && local_cache_by_name->get_context_addr() != node.context_addr)) {
      return false;
    }

    const auto &cached = local_cache_by_id ? local_cache_by_id : local_cache_by_name;
    if (node_action_t::kDelete == node.action) {
      // 完整的 name-id 键已被替换。只有按单个键删除时才能只匹配一个索引。
      if (node.node_discovery.id() != 0 && !node.node_discovery.name().empty()) {
        return false;
      }
      cached->update_version(version, true);
      global_discovery_.remove_node(cached);
    } else {
      if (protobuf_equal(cached->get_discovery_info(), node.node_discovery)) {
        cached->update_version(version, true);
        return false;
      }
      // 两个索引不一致时，原对象仍被旧索引和端点引用，不能原地改写 ID 或名称。
      new_inst = atfw::util::memory::make_strong_rc<etcd_discovery_node>();
      new_inst->copy_from(node.node_discovery, version, node.context_addr);
      if (local_cache_by_id) {
        global_discovery_.remove_node(local_cache_by_id);
      }
      if (local_cache_by_name) {
        global_discovery_.remove_node(local_cache_by_name);
      }
      global_discovery_.add_node(new_inst);
    }
    has_event = true;
  }

  // remove endpoint if got DELETE event
  if (has_event) {
    if (node_action_t::kDelete == node.action) {
      if (0 != node.node_discovery.id()) {
        get_app()->remove_endpoint(node.node_discovery.id());
      } else if (!node.node_discovery.name().empty()) {
        get_app()->remove_endpoint(node.node_discovery.name());
      }
    }

    {
      std::lock_guard<std::recursive_mutex> lock_guard{node_event_lock_};

      // notify all connector discovery event
      if (new_inst) {
        get_app()->dispatch_discovery_event(node.action, new_inst, route_changed);
        for (node_event_callback_list_t::iterator iter = node_event_callbacks_.begin();
             iter != node_event_callbacks_.end(); ++iter) {
          if (*iter) {
            (*iter)(node.action, new_inst);
          }
        }
      } else if (local_cache_by_name) {
        get_app()->trigger_event_on_discovery_event(node.action, local_cache_by_name);
        for (node_event_callback_list_t::iterator iter = node_event_callbacks_.begin();
             iter != node_event_callbacks_.end(); ++iter) {
          if (*iter) {
            (*iter)(node.action, local_cache_by_name);
          }
        }
      } else {
        get_app()->trigger_event_on_discovery_event(node.action, local_cache_by_id);
        for (node_event_callback_list_t::iterator iter = node_event_callbacks_.begin();
             iter != node_event_callbacks_.end(); ++iter) {
          if (*iter) {
            (*iter)(node.action, local_cache_by_id);
          }
        }
      }
    }
  }

  return has_event;
}

bool service_discovery_module::update_internal_watcher_event(topology_info_t &topology_info) {
  if (!topology_info.storage.info) {
    return false;
  }

  atapp_topology_info_ptr_t info_ptr{};
  if (topology_info.action == topology_action_t::kDelete) {
    std::unordered_map<uint64_t, topology_storage_t>::iterator local_cache_iter =
        internal_topology_info_set_.find(topology_info.storage.info->id());
    if (local_cache_iter == internal_topology_info_set_.end()) {
      return false;
    }

    const auto &current = local_cache_iter->second;
    if (current.context_addr != topology_info.storage.context_addr ||
        (!topology_info.storage.info->name().empty() && current.info &&
         current.info->name() != topology_info.storage.info->name()) ||
        (topology_info.storage.version.modify_revision > 0 &&
         topology_info.storage.version.modify_revision < current.version.modify_revision)) {
      return false;
    }

    info_ptr = local_cache_iter->second.info;
    internal_topology_info_set_.erase(local_cache_iter);
  } else {
    std::unordered_map<uint64_t, topology_storage_t>::iterator local_cache_iter =
        internal_topology_info_set_.find(topology_info.storage.info->id());
    if (local_cache_iter != internal_topology_info_set_.end()) {
      if (local_cache_iter->second.context_addr != topology_info.storage.context_addr) {
        // 已存在的节点不属于当前 context，视为过期或乱序事件，不触发回调
        LIBATAPP_MACRO_ETCD_CLUSTER_LOG_WARNING(
            cluster_context_->etcd_module_.get_etcd_cluster(),
            "Received topology event with id {} from context {}, but current context is {}, ignore it",
            topology_info.storage.info->id(),
            reinterpret_cast<void *>(topology_info.storage.context_addr),      // NOLINT(performance-no-int-to-ptr)
            reinterpret_cast<void *>(local_cache_iter->second.context_addr));  // NOLINT(performance-no-int-to-ptr)
        return false;
      }

      if (topology_info.storage.version.modify_revision > 0 &&
          topology_info.storage.version.modify_revision < local_cache_iter->second.version.modify_revision) {
        return false;
      }
      bool changed = topology_update_version(local_cache_iter->second, topology_info.storage.version, true);

      // 未变化
      if (local_cache_iter->second.info &&
          atapp_topology_equal(*local_cache_iter->second.info, *topology_info.storage.info)) {
        return false;
      }

      // 版本未更新时，视为过期或乱序事件，不触发回调
      if (!changed) {
        return false;
      }
      local_cache_iter->second.info = topology_info.storage.info;
      info_ptr = local_cache_iter->second.info;
    } else {
      internal_topology_info_set_[topology_info.storage.info->id()] = topology_info.storage;
      info_ptr = topology_info.storage.info;
    }
  }

  {
    std::lock_guard<std::recursive_mutex> lock_guard{topology_info_event_lock_};
    get_app()->trigger_event_on_topology_event(topology_info.action, info_ptr, topology_info.storage.version);

    for (topology_info_event_callback_list_t::iterator iter = topology_info_event_callbacks_.begin();
         iter != topology_info_event_callbacks_.end(); ++iter) {
      if (*iter) {
        (*iter)(topology_info.action, info_ptr, topology_info.storage.version);
      }
    }
  }

  return true;
}

void service_discovery_module::service_discovery_cluster_context::reset_internal_watchers_and_keepalives() {
  if (data_->internal_discovery_watcher_by_name_) {
    etcd_module_.get_etcd_cluster().remove_watcher(data_->internal_discovery_watcher_by_name_);
    data_->internal_discovery_watcher_by_name_.reset();
  }

  if (data_->internal_discovery_watcher_by_id_) {
    etcd_module_.get_etcd_cluster().remove_watcher(data_->internal_discovery_watcher_by_id_);
    data_->internal_discovery_watcher_by_id_.reset();
  }

  if (data_->internal_topology_watcher_) {
    etcd_module_.get_etcd_cluster().remove_watcher(data_->internal_topology_watcher_);
    data_->internal_topology_watcher_.reset();
  }

  for (auto &ka : data_->internal_discovery_keepalive_actors_) {
    if (ka) {
      etcd_module_.get_etcd_cluster().remove_keepalive(ka);
    }
  }
  for (auto &ka : data_->internal_topology_keepalive_actors_) {
    if (ka) {
      etcd_module_.get_etcd_cluster().remove_keepalive(ka);
    }
  }

  data_->internal_discovery_keepalive_actors_.clear();
  data_->internal_topology_keepalive_actors_.clear();
}

LIBATAPP_MACRO_NAMESPACE_END
