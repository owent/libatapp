// Copyright 2026 atframework
//
// Created by owent

#include "atframe/atapp.h"

#include <libatbus.h>
#include <libatbus_protocol.h>

#include <algorithm/crypto_cipher.h>
#include <gsl/select-gsl.h>
#include <std/explicit_declare.h>
#include <xxhash.h>

#if defined(ATFRAMEWORK_UTILS_CRYPTO_USE_OPENSSL) || defined(ATFRAMEWORK_UTILS_CRYPTO_USE_LIBRESSL) || \
    defined(ATFRAMEWORK_UTILS_CRYPTO_USE_BORINGSSL)
#  include <openssl/ssl.h>
#endif

#include <algorithm/sha.h>
#include <common/file_system.h>
#include <common/platform_compat.h>
#include <common/string_oprs.h>
#include <memory/rc_ptr.h>
#include <nostd/mutex.h>

#include <cli/shell_font.h>
#include <log/log_sink_file_backend.h>

#if !defined(_WIN32)
#  include <sys/resource.h>
#  include <sys/time.h>
#endif

#include <assert.h>
#include <signal.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#if !(defined(ATFRAMEWORK_UTILS_THREAD_TLS_USE_PTHREAD) && ATFRAMEWORK_UTILS_THREAD_TLS_USE_PTHREAD) && \
    __cplusplus >= 201103L
#  include <mutex>
#endif

#include "atframe/atapp_conf.h"
#include "atframe/atapp_conf_rapidjson.h"
#include "atframe/atapp_windows_minidump.h"
#include "atframe/modules/service_discovery_module.h"
#include "atframe/modules/worker_pool_module.h"

#include "atframe/connectors/atapp_connector_atbus.h"
#include "atframe/connectors/atapp_connector_loopback.h"

#define ATAPP_DEFAULT_STOP_TIMEOUT 30000
#define ATAPP_DEFAULT_CUSTOM_TIMER_TICK_MS 100

LIBATAPP_MACRO_NAMESPACE_BEGIN
app *app::last_instance_ = nullptr;

namespace {
enum class atapp_pod_stateful_index : int32_t {
  kUnset = -2,
  kInvalid = -1,
};
}

namespace {
static void _app_close_timer_handle(uv_handle_t *handle) {
  ::atframework::atapp::app::timer_ptr_t *ptr =
      reinterpret_cast<::atframework::atapp::app::timer_ptr_t *>(handle->data);
  if (nullptr == ptr) {
    if (nullptr != handle->loop) {
      uv_stop(handle->loop);
    }
    return;
  }

  delete ptr;
}

static std::pair<uint64_t, const char *> make_size_showup(uint64_t sz) {
  const char *unit = "KB";
  if (sz > 102400) {
    sz /= 1024;
    unit = "MB";
  }

  if (sz > 102400) {
    sz /= 1024;
    unit = "GB";
  }

  if (sz > 102400) {
    sz /= 1024;
    unit = "TB";
  }

  return std::pair<uint64_t, const char *>(sz, unit);
}

ATFW_UTIL_FORCEINLINE static uint64_t chrono_to_libuv_duration(const ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::Duration &in,
                                                               uint64_t default_value) {
  uint64_t ret = static_cast<uint64_t>((in.seconds() * 1000) + (in.nanos() / 1000000));
  if (ret <= 0) {
    ret = default_value;
  }

  return ret;
}

ATFW_UTIL_FORCEINLINE static uint64_t chrono_to_libuv_duration(std::chrono::system_clock::duration in) {
  auto ret = std::chrono::duration_cast<std::chrono::milliseconds>(in).count();
  if (ret < 0) {
    ret = 0;
  }

  return static_cast<uint64_t>(ret);
}

static void atapp_global_init_impl() {
  uv_loop_t loop;
  // Call uv_loop_init() to initialize the global data.
  uv_loop_init(&loop);
  uv_loop_configure(&loop, UV_METRICS_IDLE_TIME);
  uv_loop_close(&loop);
}

static void atapp_global_init_once() {
#if defined(ATFRAMEWORK_UTILS_THREAD_TLS_USE_PTHREAD) && ATFRAMEWORK_UTILS_THREAD_TLS_USE_PTHREAD
  static pthread_once_t gt_atapp_global_init_flag = PTHREAD_ONCE_INIT;
  (void)pthread_once(&gt_atapp_global_init_flag, atapp_global_init_impl);
#elif __cplusplus >= 201103L
  static std::once_flag gt_atapp_global_init_flag;
  std::call_once(gt_atapp_global_init_flag, atapp_global_init_impl);
#endif
}

static std::chrono::milliseconds get_default_system_clock_granularity() {
// This interval will be rounded up to the system clock granularity, which is 1 / (getconf CLK_TCK) on Linux.
// + Most Linux systems have a CLK_TCK of 100, so the interval is rounded to 10ms.
// + Windows usually use 15.6ms
#ifdef _SC_CLK_TCK
  auto clk_tck = sysconf(_SC_CLK_TCK);
  if (clk_tck > 0 && clk_tck < 1000) {
    return std::chrono::milliseconds{1000 / clk_tck};
  }
#endif
  return std::chrono::milliseconds{10};
}

template <class TFn>
static bool internal_setup_signal_action(int sig, TFn fn) {
#ifdef WIN32
  signal(sig, fn);
#else
  struct sigaction newact;
  memset(&newact, 0, sizeof(newact));
  newact.sa_handler = fn;
  if (sigaction(sig, &newact, nullptr) == -1) {
    return false;
  }
#endif
  return true;
}

template <class Rep, class Period>
static time_t get_custom_timer_tick_offset(std::chrono::duration<Rep, Period> dur) {
  return static_cast<time_t>(std::chrono::duration_cast<std::chrono::milliseconds>(dur).count() /
                             ATAPP_DEFAULT_CUSTOM_TIMER_TICK_MS);
}

inline static time_t get_custom_timer_tick(std::chrono::system_clock::time_point tp) {
  return get_custom_timer_tick_offset(tp.time_since_epoch());
}

static atbus::protocol::ATBUS_CRYPTO_ALGORITHM_TYPE convert_atbus_configure(
    protocol::ATAPP_CRYPTO_ALGORITHM_TYPE algo) {
  switch (algo) {
    case protocol::ATAPP_CRYPTO_ALGORITHM_NONE:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_NONE;
    case protocol::ATAPP_CRYPTO_ALGORITHM_XXTEA:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_XXTEA;
    case protocol::ATAPP_CRYPTO_ALGORITHM_AES_128_CBC:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_AES_128_CBC;
    case protocol::ATAPP_CRYPTO_ALGORITHM_AES_192_CBC:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_AES_192_CBC;
    case protocol::ATAPP_CRYPTO_ALGORITHM_AES_256_CBC:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_AES_256_CBC;
    case protocol::ATAPP_CRYPTO_ALGORITHM_AES_128_GCM:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_AES_128_GCM;
    case protocol::ATAPP_CRYPTO_ALGORITHM_AES_192_GCM:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_AES_192_GCM;
    case protocol::ATAPP_CRYPTO_ALGORITHM_AES_256_GCM:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_AES_256_GCM;
    case protocol::ATAPP_CRYPTO_ALGORITHM_CHACHA20:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_CHACHA20;
    case protocol::ATAPP_CRYPTO_ALGORITHM_CHACHA20_POLY1305_IETF:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_CHACHA20_POLY1305_IETF;
    case protocol::ATAPP_CRYPTO_ALGORITHM_XCHACHA20_POLY1305_IETF:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_XCHACHA20_POLY1305_IETF;
    default:
      return atbus::protocol::ATBUS_CRYPTO_ALGORITHM_NONE;
  }
}

static atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_TYPE convert_atbus_configure(
    protocol::ATAPP_CRYPTO_KEY_EXCHANGE_TYPE algo) {
  switch (algo) {
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_NONE:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_NONE;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_X25519:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_X25519;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_SECP256R1:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_SECP256R1;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_SECP384R1:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_SECP384R1;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_SECP521R1:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_SECP521R1;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_ML_KEM_512:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_ML_KEM_512;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_ML_KEM_768:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_ML_KEM_768;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_ML_KEM_1024:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_ML_KEM_1024;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_X25519_ML_KEM_768:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_X25519_ML_KEM_768;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_SECP256R1_ML_KEM_768:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_SECP256R1_ML_KEM_768;
    case protocol::ATAPP_CRYPTO_KEY_EXCHANGE_SECP384R1_ML_KEM_1024:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_SECP384R1_ML_KEM_1024;
    default:
      return atbus::protocol::ATBUS_CRYPTO_KEY_EXCHANGE_NONE;
  }
}

static atbus::protocol::ATBUS_COMPRESSION_ALGORITHM_TYPE convert_atbus_configure(
    protocol::ATAPP_COMPRESSION_ALGORITHM_TYPE algo) {
  switch (algo) {
    case protocol::ATAPP_COMPRESSION_ALGORITHM_NONE:
      return atbus::protocol::ATBUS_COMPRESSION_ALGORITHM_NONE;
    case protocol::ATAPP_COMPRESSION_ALGORITHM_ZSTD:
      return atbus::protocol::ATBUS_COMPRESSION_ALGORITHM_ZSTD;
    case protocol::ATAPP_COMPRESSION_ALGORITHM_LZ4:
      return atbus::protocol::ATBUS_COMPRESSION_ALGORITHM_LZ4;
    case protocol::ATAPP_COMPRESSION_ALGORITHM_SNAPPY:
      return atbus::protocol::ATBUS_COMPRESSION_ALGORITHM_SNAPPY;
    case protocol::ATAPP_COMPRESSION_ALGORITHM_ZLIB:
      return atbus::protocol::ATBUS_COMPRESSION_ALGORITHM_ZLIB;
    default:
      return atbus::protocol::ATBUS_COMPRESSION_ALGORITHM_NONE;
  }
}

static atbus::protocol::ATBUS_COMPRESSION_LEVEL convert_atbus_configure(protocol::ATAPP_COMPRESSION_LEVEL algo) {
  switch (algo) {
    case protocol::ATAPP_COMPRESSION_LEVEL_DEFAULT:
      return atbus::protocol::ATBUS_COMPRESSION_LEVEL_DEFAULT;
    case protocol::ATAPP_COMPRESSION_LEVEL_STORAGE:
      return atbus::protocol::ATBUS_COMPRESSION_LEVEL_STORAGE;
    case protocol::ATAPP_COMPRESSION_LEVEL_FAST:
      return atbus::protocol::ATBUS_COMPRESSION_LEVEL_FAST;
    case protocol::ATAPP_COMPRESSION_LEVEL_LOW_CPU:
      return atbus::protocol::ATBUS_COMPRESSION_LEVEL_LOW_CPU;
    case protocol::ATAPP_COMPRESSION_LEVEL_BALANCED:
      return atbus::protocol::ATBUS_COMPRESSION_LEVEL_BALANCED;
    case protocol::ATAPP_COMPRESSION_LEVEL_HIGH_RATIO:
      return atbus::protocol::ATBUS_COMPRESSION_LEVEL_HIGH_RATIO;
    case protocol::ATAPP_COMPRESSION_LEVEL_MAX_RATIO:
      return atbus::protocol::ATBUS_COMPRESSION_LEVEL_MAX_RATIO;
    default:
      return atbus::protocol::ATBUS_COMPRESSION_LEVEL_DEFAULT;
  }
}

// 计算 bus.inherited_labels 的指纹, 供服务发现刷新端点时的同版本跳过判断使用。
// 调用前必须先排序, 使配置顺序不影响指纹
static uint64_t hash_inherited_labels(const ::google::protobuf::RepeatedPtrField<std::string> &labels) noexcept {
  uint64_t ret = 0;
  for (const auto &label : labels) {
    XXH64_hash_t label_hash = XXH3_64bits_withSeed(reinterpret_cast<const void *>(label.data()), label.size(),
                                                   static_cast<XXH64_hash_t>(LIBATAPP_MACRO_HASH_MAGIC_NUMBER));
    // boost::hash_combine 合并每个标签的散列, 使指纹覆盖标签边界
    ret ^= label_hash + 0x9e3779b97f4a7c15ULL + (ret << 6) + (ret >> 2);
  }
  return ret;
}

static void apply_atbus_configure(atbus::node::conf_t &to, const protocol::atbus_configure &from,
                                  const protocol::atapp_metadata &metadata) {
  atbus::node::default_conf(&to);

  to.upstream_address = from.proxy();
  to.loop_times = from.loop_times();
  to.ttl = from.ttl();
  to.backlog = from.backlog();
  to.access_token_max_number = static_cast<size_t>(from.access_token_max_number());
  {
    to.access_tokens.reserve(static_cast<size_t>(from.access_tokens_size()));
    for (int i = 0; i < from.access_tokens_size(); ++i) {
      const std::string &access_token = from.access_tokens(i);
      to.access_tokens.push_back(std::vector<unsigned char>());
      to.access_tokens.back().assign(
          reinterpret_cast<const unsigned char *>(access_token.data()),
          reinterpret_cast<const unsigned char *>(access_token.data()) + access_token.size());
    }
  }
  to.overwrite_listen_path = from.overwrite_listen_path();
#ifdef ATBUS_MACRO_AUDP_V1
  constexpr uint32_t kAudpAllModes = 0b1111;
  const auto &audp = from.audp();
  for (const auto &permission : audp.permissions()) {
    if (permission.credential_index() < to.access_tokens.size()) {
      to.audp_permissions.push_back({static_cast<size_t>(permission.credential_index()), permission.bus_id(),
                                     permission.incoming(), permission.outgoing(), permission.commands()});
    }
  }
  to.audp_max_udp = audp.max_udp();
  to.audp_combined_registration = audp.combined_registration();
  to.audp_supported_modes = kAudpAllModes & ~audp.disabled_modes();
  to.audp_send_coalesce = !audp.disable_send_coalesce();
  to.audp_redundancy_ratio = audp.redundancy_ratio();
#endif

  protobuf_to_chrono_set_duration(to.first_idle_timeout, from.first_idle_timeout());
  protobuf_to_chrono_set_duration(to.ping_interval, from.ping_interval());
  protobuf_to_chrono_set_duration(to.retry_interval, from.retry_interval());
  protobuf_to_chrono_set_duration(to.max_retry_interval, from.reconnect_max_interval());

  // network scope
  to.scope = metadata.scope();
  to.namespace_name = metadata.namespace_name();
  to.node_labels.clear();
  to.node_labels.reserve(
      (std::min)(static_cast<size_t>(metadata.labels_size()), static_cast<size_t>(from.inherited_labels_size())));
  std::unordered_set<std::string> inherited_labels_set;
  inherited_labels_set.reserve(static_cast<size_t>(from.inherited_labels_size()));
  for (const auto &label_k : from.inherited_labels()) {
    inherited_labels_set.insert(label_k);
  }
  for (const auto &label_kv : metadata.labels()) {
    if (inherited_labels_set.find(label_kv.first) != inherited_labels_set.end() && !label_kv.second.empty()) {
      to.node_labels[label_kv.first] = label_kv.second;
    }
  }
  to.gateway.clear();
  to.gateway.reserve(static_cast<size_t>(from.gateways_size()));
  for (const auto &gw : from.gateways()) {
    if (gw.address().empty()) {
      continue;
    }
    to.gateway.push_back(atbus::node::gateway_t());
    auto &gw_cfg = to.gateway.back();
    gw_cfg.address = gw.address();
    gw_cfg.match_scope = gw.match_scope();
    gw_cfg.match_hosts.reserve(static_cast<size_t>(gw.match_hosts().size()));
    gw_cfg.match_hosts = {gw.match_hosts().begin(), gw.match_hosts().end()};
    gw_cfg.match_namespaces.reserve(static_cast<size_t>(gw.match_namespaces().size()));
    gw_cfg.match_namespaces = {gw.match_namespaces().begin(), gw.match_namespaces().end()};
    gw_cfg.match_labels.reserve(
        (std::min)(static_cast<size_t>(gw.match_labels().size()), static_cast<size_t>(from.inherited_labels_size())));
    for (const auto &label_kv : gw.match_labels()) {
      if (inherited_labels_set.find(label_kv.first) != inherited_labels_set.end() && !label_kv.second.empty()) {
        gw_cfg.match_labels[label_kv.first] = label_kv.second;
      }
    }
  }

  to.fault_tolerant = static_cast<size_t>(from.fault_tolerant());
  to.message_size = static_cast<size_t>(from.message_size());
  to.receive_buffer_size = static_cast<size_t>(from.receive_buffer_size());
  to.send_buffer_size = static_cast<size_t>(from.send_buffer_size());
  to.send_buffer_number = static_cast<size_t>(from.send_buffer_number());

  // crypto
  to.crypto_key_exchange_type = convert_atbus_configure(from.crypto().key_exchange_type());
  protobuf_to_chrono_set_duration(to.crypto_key_refresh_interval, from.crypto().key_refresh_interval());
  to.crypto_allow_algorithms.clear();
  to.crypto_allow_algorithms.reserve(static_cast<size_t>(from.crypto().algorithm_size()));
  for (int i = 0; i < from.crypto().algorithm_size(); ++i) {
    to.crypto_allow_algorithms.push_back(convert_atbus_configure(from.crypto().algorithm(i)));
  }

  // compression
  to.compression_allow_algorithms.clear();
  to.compression_allow_algorithms.reserve(static_cast<size_t>(from.compression().algorithm_size()));
  for (int i = 0; i < from.compression().algorithm_size(); ++i) {
    to.compression_allow_algorithms.push_back(convert_atbus_configure(from.compression().algorithm(i)));
  }
  to.compression_level = convert_atbus_configure(from.compression().level());

  // topology labels
  to.topology_labels.clear();
  to.topology_labels.reserve(static_cast<size_t>(from.topology().data().label_size()));
  for (const auto &label_kv : from.topology().data().label()) {
    to.topology_labels[label_kv.first] = label_kv.second;
  }
}

#if !defined(NDEBUG)
static std::chrono::system_clock::duration &atapp_get_sys_now_offset() {
  static std::chrono::system_clock::duration offset = std::chrono::system_clock::duration::zero();
  return offset;
}
#endif

}  // namespace

struct LIBATAPP_MACRO_API curl_multi_guard_type {
  curl_multi_guard_type() { init_result = curl_global_init(CURL_GLOBAL_ALL); }
  ~curl_multi_guard_type() {
    if (init_result == CURLE_OK) {
      curl_global_cleanup();
    }
  }
  curl_multi_guard_type(const curl_multi_guard_type &) = delete;
  curl_multi_guard_type &operator=(const curl_multi_guard_type &) = delete;
  int init_result;
};

namespace {
static std::shared_ptr<curl_multi_guard_type> create_curl_multi_guard() {
  static std::shared_ptr<curl_multi_guard_type> guard = []() -> std::shared_ptr<curl_multi_guard_type> {
    auto g = std::make_shared<curl_multi_guard_type>();
    if (g->init_result != 0) {
      return nullptr;
    }
    return g;
  }();
  return guard;
}
}  // namespace

LIBATAPP_MACRO_API app::message_t::message_t() : type(0), message_sequence(0), metadata(nullptr) {}
LIBATAPP_MACRO_API app::message_t::~message_t() {}

LIBATAPP_MACRO_API app::message_t::message_t(const message_t &other) : type(0), message_sequence(0), metadata(nullptr) {
  (*this) = other;
}

LIBATAPP_MACRO_API app::message_t &app::message_t::operator=(const message_t &other) {
  if (this == &other) {
    return *this;
  }
  type = other.type;
  message_sequence = other.message_sequence;
  data = other.data;
  metadata = other.metadata;
  return *this;
}

LIBATAPP_MACRO_API app::message_sender_t::message_sender_t() : direct_source_id(0), id(0), remote(nullptr) {}
LIBATAPP_MACRO_API app::message_sender_t::~message_sender_t() {}

LIBATAPP_MACRO_API app::message_sender_t::message_sender_t(const message_sender_t &other)
    : direct_source_id(0), id(0), remote(nullptr) {
  (*this) = other;
}

LIBATAPP_MACRO_API app::message_sender_t &app::message_sender_t::operator=(const message_sender_t &other) {
  if (this == &other) {
    return *this;
  }
  direct_source_id = other.direct_source_id;
  id = other.id;
  name = other.name;
  remote = other.remote;
  return *this;
}

LIBATAPP_MACRO_API app::flag_guard_t::flag_guard_t(app &owner, flag_t f) : owner_(&owner), flag_(f) {
  if (owner_->check_flag(flag_)) {
    owner_ = nullptr;
    return;
  }

  owner_->set_flag(flag_, true);
}

LIBATAPP_MACRO_API app::flag_guard_t::~flag_guard_t() {
  if (nullptr == owner_) {
    return;
  }

  owner_->set_flag(flag_, false);
}

LIBATAPP_MACRO_API app::app()
    : setup_result_(0),
      owner_pid_(atbus::node::get_pid()),
      pending_signals_{},
      ev_loop_(nullptr),
      flags_(0),
      mode_(mode_t::kCustom),
      tick_clock_granularity_(std::chrono::milliseconds::zero()),
      custom_timer_controller_(gsl::make_unique<jiffies_timer_t>()) {
  if (nullptr == last_instance_) {
#if defined(OPENSSL_VERSION_NUMBER)
#  if OPENSSL_VERSION_NUMBER < 0x10100000L
    SSL_library_init();
#  else
    OPENSSL_init_ssl(0, nullptr);
#  endif
#endif
#ifdef ATFW_UTIL_MACRO_CRYPTO_CIPHER_ENABLED
    atfw::util::crypto::cipher::init_global_algorithm();
#endif
  }

  last_instance_ = this;

  conf_.id = 0;
  conf_.execute_path = nullptr;
  conf_.upgrade_mode = false;
  conf_.runtime_pod_stateful_index = static_cast<int32_t>(atapp_pod_stateful_index::kUnset);
  conf_.timer_tick_interval =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds{8});
  conf_.timer_tick_round_timeout =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds{128});
  conf_.timer_reserve_permille = 10;
  conf_.timer_reserve_interval_min =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::microseconds{100});
  conf_.timer_reserve_interval_max =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{1});
  conf_.timer_reserve_interval_tick = std::chrono::system_clock::duration{conf_.timer_tick_interval.count() *
                                                                          (1000 - conf_.timer_reserve_permille) / 1000};

  atfw::util::time::time_utility::update();
  tick_timer_.last_tick_timepoint = get_sys_now();
  tick_timer_.last_stop_timepoint = std::chrono::system_clock::from_time_t(0);
  tick_timer_.internal_break = nullptr;
  tick_timer_.tick_compensation = std::chrono::system_clock::duration::zero();

  stats_.last_checkpoint_min = 0;
  stats_.endpoint_wake_count = 0;
  stats_.internal_etcd.sum_error_requests = 0;
  stats_.internal_etcd.continue_error_requests = 0;
  stats_.internal_etcd.sum_success_requests = 0;
  stats_.internal_etcd.continue_success_requests = 0;
  stats_.internal_etcd.sum_create_requests = 0;
  stats_.last_proc_event_count = 0;
  stats_.receive_custom_command_request_count = 0;
  stats_.receive_custom_command_reponse_count = 0;

  atbus_connector_ = add_connector<atapp_connector_atbus>();
  loopback_connector_ = add_connector<atapp_connector_loopback>();

  // internal modules
  internal_module_worker_pool_ = std::make_shared<atapp::worker_pool_module>();
  add_module(internal_module_worker_pool_);
  internal_module_service_discovery_ = std::make_shared<atapp::service_discovery_module>();
  add_module(internal_module_service_discovery_);

  atapp_global_init_once();
}

bool app::is_fork_child() const noexcept {
#if defined(__unix__) || defined(__APPLE__)
  return owner_pid_ != atbus::node::get_pid();
#else
  return false;
#endif
}

LIBATAPP_MACRO_API app::~app() {
  set_flag(flag_t::kDestroying, true);
  if (is_inited() && !is_closed()) {
    if (!is_closing()) {
      stop();
    }

    atfw::util::time::time_utility::update();
    atfw::util::time::time_utility::raw_time_t now = get_sys_now();
    tick_timer_.last_tick_timepoint = now;
    process_custom_timers();
    std::chrono::seconds offset_sec = std::chrono::seconds{get_origin_configure().timer().stop_timeout().seconds()};
    std::chrono::nanoseconds offset_nanos =
        std::chrono::nanoseconds{get_origin_configure().timer().stop_timeout().nanos()};
    atfw::util::time::time_utility::raw_time_t timeout = now;
    if (offset_sec > std::chrono::seconds{0} || offset_nanos >= std::chrono::nanoseconds{1000000}) {
      timeout += std::chrono::duration_cast<std::chrono::system_clock::duration>(offset_sec);
      timeout += std::chrono::duration_cast<std::chrono::system_clock::duration>(offset_nanos);
    } else {
      timeout += std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{30});
    }

    while (!is_closed() && timeout > now) {
      run_once(0, timeout - now);

      atfw::util::time::time_utility::update();
      process_custom_timers();

      now = atfw::util::time::time_utility::sys_now();
      tick_timer_.last_tick_timepoint = now;
    }
  }

  while (!endpoint_index_by_id_.empty() || !endpoint_index_by_name_.empty()) {
    endpoint_index_by_id_t endpoint_index_by_id;
    endpoint_index_by_name_t endpoint_index_by_name;
    endpoint_index_by_id.swap(endpoint_index_by_id_);
    endpoint_index_by_name.swap(endpoint_index_by_name_);
    for (auto &endpoint : endpoint_index_by_id) {
      if (endpoint.second) {
        atapp_endpoint::internal_accessor::close(*endpoint.second);
      }
    }
    for (auto &endpoint : endpoint_index_by_name) {
      if (endpoint.second) {
        atapp_endpoint::internal_accessor::close(*endpoint.second);
      }
    }
  }
  endpoint_waker_.clear();

  for (module_ptr_t &mod : modules_) {
    if (mod && mod->owner_ == this) {
      mod->deactive();
      mod->on_unbind();
      mod->owner_ = nullptr;
    }
  }

  {
    std::lock_guard<std::recursive_mutex> lock_guard{connectors_lock_};

    auto connectors = connectors_;

    for (auto &connector : connectors_) {
      if (!connector) {
        continue;
      }

      connector->cleanup();
    }

    atbus_connector_.reset();
    loopback_connector_.reset();
    connectors_.clear();
  }

  // reset atbus first, make sure atbus ref count is greater than 0 when reset it
  // some inner async deallocate action will add ref count and we should make sure
  // atbus is not destroying
  if (bus_node_) {
    bus_node_->reset();
    bus_node_.reset();
  }

  // reset curl multi
  if (curl_multi_) {
    atfw::util::network::http_request::destroy_curl_multi(curl_multi_);
  }

  // finally events
  app_evt_on_finally();

  cleanup_windows_minidump();

  // close timer
  close_timer(tick_timer_.tick_timer);
  close_timer(tick_timer_.timeout_timer);

  assert(!tick_timer_.tick_timer);
  assert(!tick_timer_.timeout_timer);

  if (this == last_instance_) {
    last_instance_ = nullptr;
  }

#ifdef ATFW_UTIL_MACRO_CRYPTO_CIPHER_ENABLED
  atfw::util::crypto::cipher::cleanup_global_algorithm();
#endif
}

LIBATAPP_MACRO_API int app::run(ev_loop_t *ev_loop, int argc, const char **argv, void *priv_data) {
  if (0 != setup_result_) {
    return setup_result_;
  }

  if (check_flag(flag_t::kInCallback)) {
    return 0;
  }

  if (is_closed()) {
    return EN_ATAPP_ERR_ALREADY_CLOSED;
  }

  if (false == check_flag(flag_t::kInitialized)) {
    int res = init(ev_loop, argc, argv, priv_data);
    if (res < 0) {
      return res;
    }
  }

  if (mode_t::kStart != mode_) {
    return 0;
  }

  int ret = 0;
  while (!is_closed()) {
    ret = run_inner(UV_RUN_DEFAULT);
  }

  return ret;
}  // namespace atapp

LIBATAPP_MACRO_API int app::init(ev_loop_t *ev_loop, int argc, const char **argv, void *priv_data) {
  if (is_fork_child()) {
    return EN_ATAPP_ERR_FORK_STATE;
  }

  if (check_flag(flag_t::kInitialized)) {
    return EN_ATAPP_ERR_ALREADY_INITED;
  }

  if (check_flag(flag_t::kInCallback)) {
    return 0;
  }

  if (check_flag(flag_t::kInitializing)) {
    return EN_ATAPP_ERR_RECURSIVE_CALL;
  }
  flag_guard_t init_flag_guard(*this, flag_t::kInitializing);

  setup_result_ = 0;

  // update time first
  atfw::util::time::time_utility::update();
  tick_timer_.last_tick_timepoint = get_sys_now();
  custom_timer_controller_->init(get_custom_timer_tick(tick_timer_.last_tick_timepoint));

  // step 1. bind default options
  // step 2. load options from cmd line
  setup_option(argc, argv, priv_data);
  setup_command();

  // step 3. if not in show mode, exit 0
  if (mode_t::kInfo == mode_) {
    return 0;
  }
  if (mode_t::kHelp == mode_) {
    print_help();
    return 0;
  }

// Ignore SIGPIPE
#ifndef WIN32
  if (mode_ != mode_t::kCustom && mode_ != mode_t::kStop && mode_ != mode_t::kReload) {
    // Ignore SIGPIPE because startup log may use closed stdin, stdout or stderr
    internal_setup_signal_action(SIGPIPE, SIG_IGN);
  }
#endif

  setup_startup_log();

  if (mode_ != mode_t::kCustom && mode_ != mode_t::kStop && mode_ != mode_t::kReload) {
    int ret = setup_signal();
    if (ret < 0) {
      FWLOGERROR("setup signal failed");
      write_startup_error_file(ret);
      return setup_result_ = ret;
    }
  }

  // step 4. load options from cmd line
  if (nullptr == ev_loop) {
    ev_loop = uv_default_loop();
  }

  ev_loop_ = ev_loop;
  conf_.bus_conf.ev_loop = ev_loop;
  uv_loop_configure(ev_loop, UV_METRICS_IDLE_TIME);
  int ret = reload();
  if (ret < 0) {
    FWLOGERROR("load configure failed");
    return setup_result_ = ret;
  }

  // step 5. if not in start mode, send cmd
  switch (mode_) {
    case mode_t::kStart: {
      break;
    }
    case mode_t::kCustom:
    case mode_t::kStop:
    case mode_t::kReload: {
      return send_last_command(ev_loop);
    }
    default: {
      return setup_result_ = 0;
    }
  }

  // all modules setup
  for (module_ptr_t &mod : modules_) {
    if (mod->is_enabled()) {
      ret = mod->setup(conf_);
      if (ret < 0) {
        FWLOGERROR("setup module {} failed", mod->name());
        write_startup_error_file(ret);
        return setup_result_ = ret;
      }
    }
  }

  // setup timeout timer for initialization
  bool hold_timeout_timer = setup_timeout_timer(conf_.origin.timer().initialize_timeout());
  auto timeout_timer_guard = gsl::finally([hold_timeout_timer, this]() {
    if (hold_timeout_timer) {
      close_timer(this->tick_timer_.timeout_timer);
    }
  });

  WLOG_GETCAT(atfw::util::log::log_wrapper::categorize_t::DEFAULT)->clear_sinks();
  ret = setup_log();
  if (ret < 0) {
    FWLOGERROR("setup log failed");
    write_startup_error_file(ret);
    return setup_result_ = ret;
  }

  if (check_flag(flag_t::kTimeout)) {
    setup_result_ = EN_ATAPP_ERR_OPERATION_TIMEOUT;
    return setup_result_;
  }

  if (setup_tick_timer() < 0) {
    FWLOGERROR("setup timer failed");
    bus_node_.reset();
    write_startup_error_file(EN_ATAPP_ERR_SETUP_TIMER);
    return setup_result_ = EN_ATAPP_ERR_SETUP_TIMER;
  }

  ret = setup_atbus();
  if (ret < 0) {
    FWLOGERROR("setup atbus failed");
    bus_node_.reset();
    write_startup_error_file(ret);
    return setup_result_ = ret;
  }

  ret = setup_curl_multi();
  if (ret < 0) {
    FWLOGERROR("setup curl multi failed");
    bus_node_.reset();
    write_startup_error_file(ret);
    return setup_result_ = ret;
  }

  // all modules reload
  stats_.module_reload.clear();
  stats_.module_reload.reserve(modules_.size());
  for (module_ptr_t &mod : modules_) {
    if (mod->is_enabled()) {
      std::chrono::system_clock::time_point previous_timepoint = std::chrono::system_clock::now();
      ret = mod->reload();
      std::chrono::system_clock::time_point current_timepoint = std::chrono::system_clock::now();
      stats_data_module_reload_t reload_stats;
      reload_stats.module = mod;
      reload_stats.cost = current_timepoint - previous_timepoint;
      reload_stats.result = ret;
      stats_.module_reload.emplace_back(std::move(reload_stats));
      if (ret < 0) {
        FWLOGERROR("load configure of {} failed", mod->name());
        write_startup_error_file(ret);
        return setup_result_ = ret;
      }
    }
  }

  if (check_flag(flag_t::kTimeout)) {
    setup_result_ = EN_ATAPP_ERR_OPERATION_TIMEOUT;
    return setup_result_;
  }

  // all modules init
  size_t inited_mod_idx = 0;
  size_t init_failed_mod_idx = std::numeric_limits<size_t>::max();
  int mod_init_res = 0;
  for (; mod_init_res >= 0 && inited_mod_idx < modules_.size(); ++inited_mod_idx) {
    if (modules_[inited_mod_idx]->is_enabled()) {
      mod_init_res = modules_[inited_mod_idx]->init();
      if (mod_init_res < 0) {
        FWLOGERROR("initialize {} failed", modules_[inited_mod_idx]->name());
        init_failed_mod_idx = inited_mod_idx;
        break;
      }

      modules_[inited_mod_idx]->active();
      ++stats_.last_proc_event_count;

      if (check_flag(flag_t::kTimeout)) {
        mod_init_res = EN_ATAPP_ERR_OPERATION_TIMEOUT;
        FWLOGERROR("initialze {} success but atapp timeout", modules_[inited_mod_idx]->name());
        break;
      }
    }
  }

  if (mod_init_res >= 0) {
    // callback of all modules inited
    if (evt_on_all_module_inited_) {
      evt_on_all_module_inited_(*this);
    }

    // maybe timeout in callback
    if (check_flag(flag_t::kTimeout)) {
      mod_init_res = EN_ATAPP_ERR_OPERATION_TIMEOUT;
    }
  }

  // cleanup all inited modules if failed
  if (mod_init_res < 0) {
    size_t inited_mod_end_idx = inited_mod_idx;
    if (std::numeric_limits<size_t>::max() == init_failed_mod_idx && inited_mod_idx < modules_.size() &&
        modules_[inited_mod_idx] && modules_[inited_mod_idx]->is_actived()) {
      ++inited_mod_end_idx;
    }

    init_failed_cleanup(inited_mod_end_idx, init_failed_mod_idx);
    write_startup_error_file(mod_init_res);
    return setup_result_ = mod_init_res;
  }

  // write pid file
  if (false == write_pidfile(atbus::node::get_pid())) {
    write_startup_error_file(EN_ATAPP_ERR_WRITE_PID_FILE);
    return EN_ATAPP_ERR_WRITE_PID_FILE;
  }
  if (mode_t::kStart == mode_) {
    cleanup_startup_error_file();
  }

  set_flag(flag_t::kStopped, false);
  set_flag(flag_t::kStoping, false);
  set_flag(flag_t::kInitialized, true);
  set_flag(flag_t::kRunning, true);

  // notify all module to get ready
  for (inited_mod_idx = 0; inited_mod_idx < modules_.size(); ++inited_mod_idx) {
    if (modules_[inited_mod_idx]->is_enabled()) {
      modules_[inited_mod_idx]->ready();
    }
  }

  return EN_ATAPP_ERR_SUCCESS;
}  // namespace atapp

LIBATAPP_MACRO_API int app::run_noblock(uint64_t max_event_count) {
  uint64_t evt_count = 0;
  int ret = 0;
  do {
    ret = run_inner(UV_RUN_NOWAIT);
    if (ret < 0) {
      break;
    }

    if (0 == stats_.last_proc_event_count) {
      break;
    }

    evt_count += stats_.last_proc_event_count;
  } while (0 == max_event_count || evt_count < max_event_count);

  return ret;
}

LIBATAPP_MACRO_API int app::run_once(uint64_t min_event_count, std::chrono::system_clock::duration timeout_duration) {
  ev_loop_t *loop = get_evloop();
  if (nullptr == loop) {
    return EN_ATAPP_ERR_NOT_INITED;
  }

  uint64_t evt_count = 0;
  int ret = 0;

  atfw::util::time::time_utility::raw_time_t timeout;
  if (timeout_duration.count() > 0) {
    atfw::util::time::time_utility::update();
    timeout = get_sys_now() + timeout_duration;
  }

  do {
    if (timeout_duration.count() > 0) {
      if (nullptr == tick_timer_.internal_break) {
        tick_timer_.internal_break = &timeout;
      } else if (timeout < *tick_timer_.internal_break) {
        tick_timer_.internal_break = &timeout;
      }
    }

    ret = run_inner(UV_RUN_ONCE);
    if (ret < 0) {
      break;
    }

    evt_count += stats_.last_proc_event_count;

    if (timeout_duration.count() > 0) {
      atfw::util::time::time_utility::update();
      if (timeout <= atfw::util::time::time_utility::sys_now()) {
        break;
      }
    }
  } while (evt_count < min_event_count);

  if (&timeout == tick_timer_.internal_break) {
    tick_timer_.internal_break = nullptr;
  }

  return ret;
}

LIBATAPP_MACRO_API bool app::is_inited() const noexcept { return check_flag(flag_t::kInitialized); }

LIBATAPP_MACRO_API bool app::is_running() const noexcept { return check_flag(flag_t::kRunning); }

LIBATAPP_MACRO_API bool app::is_closing() const noexcept { return check_flag(flag_t::kStoping); }

LIBATAPP_MACRO_API bool app::is_closed() const noexcept { return check_flag(flag_t::kStopped); }

namespace {
static bool guess_configure_file_is_yaml(const std::string &file_path) {
  std::fstream file;
  file.open(file_path.c_str(), std::ios::in | std::ios::binary);
  if (!file.is_open()) {
    return false;
  }

  std::string line;
  bool is_first_line = true;
  while (std::getline(file, line)) {
    if (is_first_line) {
      const unsigned char utf8_bom[3] = {0xef, 0xbb, 0xbf};
      // Skip UTF-8 BOM
      if (line.size() > 3 && 0 == memcmp(line.c_str(), utf8_bom, 3)) {
        line = line.substr(3);
      }
      is_first_line = false;
    }

    const char *begin = line.c_str();
    const char *end = line.c_str() + line.size();
    for (; *begin && begin < end; ++begin) {
      // comment line, ignore reset data of this line
      if (*begin == '#') {
        break;
      }

      // YAML: Key: Value
      //   ini section and ini key can not contain ':' or '-'
      if (*begin == ':' || *begin == '-') {
        return true;
      }

      // ini section: [SECTION NAME...]
      //   YAML root node of configure file can not be sequence
      if (*begin == '[') {
        return false;
      }

      // ini: Key = Value
      //   YAML key can not contain '=' or ';'
      if (*begin == '=' || *begin == ';') {
        return false;
      }
    }
  }

  return false;
}

static bool reload_all_configure_files(app::yaml_conf_map_t &yaml_map, atfw::util::config::ini_loader &conf_loader,
                                       std::unordered_set<std::string> &loaded_files,
                                       std::list<std::string> &pending_load_files) {
  bool ret = true;
  size_t conf_external_loaded_index = 0;

  while (!pending_load_files.empty()) {
    std::string file_rule = pending_load_files.front();
    pending_load_files.pop_front();

    if (file_rule.empty()) {
      continue;
    }

    std::string::size_type colon = std::string::npos;
    // Skip windows absolute drive
    if (file_rule.size() < 2 || file_rule[1] != ':') {
      colon = file_rule.find(':');
    }
    bool is_yaml = false;

    if (colon != std::string::npos) {
      is_yaml = (0 == UTIL_STRFUNC_STRNCASE_CMP("yml", file_rule.c_str(), colon)) ||
                (0 == UTIL_STRFUNC_STRNCASE_CMP("yaml", file_rule.c_str(), colon));
      file_rule = file_rule.substr(colon + 1);
    }

    if (loaded_files.end() != loaded_files.find(file_rule)) {
      continue;
    }
    loaded_files.insert(file_rule);

    if (colon == std::string::npos) {
      is_yaml = guess_configure_file_is_yaml(file_rule);
    }

    if (is_yaml) {
#if defined(LIBATFRAME_UTILS_ENABLE_EXCEPTION) && LIBATFRAME_UTILS_ENABLE_EXCEPTION
      try {
#endif
        yaml_map[file_rule] = YAML::LoadAllFromFile(file_rule);
        std::vector<YAML::Node> &nodes = yaml_map[file_rule];
        if (nodes.empty()) {
          yaml_map.erase(file_rule);
          continue;
        }

        // external files
        for (size_t i = 0; i < nodes.size(); ++i) {
          const YAML::Node atapp_node = nodes[i]["atapp"];
          if (!atapp_node || !atapp_node.IsMap()) {
            continue;
          }
          const YAML::Node atapp_config = atapp_node["config"];
          if (!atapp_config || !atapp_config.IsMap()) {
            continue;
          }
          const YAML::Node atapp_external = atapp_node["external"];
          if (!atapp_external) {
            continue;
          }

          if (atapp_config.IsSequence()) {
            for (size_t j = 0; j < atapp_config.size(); ++j) {
              const YAML::Node atapp_external_ele = atapp_config[j];
              if (!atapp_external_ele) {
                continue;
              }
              if (!atapp_external_ele.IsScalar()) {
                continue;
              }
              if (atapp_external_ele.Scalar().empty()) {
                continue;
              }
              pending_load_files.push_back(atapp_external_ele.Scalar());
            }
          } else if (atapp_config.IsScalar()) {
            if (!atapp_config.Scalar().empty()) {
              pending_load_files.push_back(atapp_config.Scalar());
            }
          }
        }
#if defined(LIBATFRAME_UTILS_ENABLE_EXCEPTION) && LIBATFRAME_UTILS_ENABLE_EXCEPTION
      } catch (YAML::ParserException &e) {
        FWLOGERROR("load configure file {} failed.{}", file_rule, e.what());
        ret = false;
      } catch (YAML::BadSubscript &e) {
        FWLOGERROR("load configure file {} failed.{}", file_rule, e.what());
        ret = false;
      } catch (...) {
        FWLOGERROR("load configure file {} failed.", file_rule);
        ret = false;
      }
#endif
    } else {
      conf_external_loaded_index = conf_loader.get_node("atapp.config.external").size();
      if (conf_loader.load_file(file_rule.c_str(), false) < 0) {
        FWLOGERROR("load configure file {} failed", file_rule);
        ret = false;
        continue;
      }
      FWLOGINFO("load configure file {} success", file_rule);

      // external files
      atfw::util::config::ini_value &external_paths = conf_loader.get_node("atapp.config.external");
      for (size_t i = conf_external_loaded_index; i < external_paths.size(); ++i) {
        pending_load_files.push_back(external_paths.as_cpp_string(i));
      }
    }
  }

  return ret;
}
}  // namespace

LIBATAPP_MACRO_API int app::reload() {
  if (is_fork_child()) {
    return EN_ATAPP_ERR_FORK_STATE;
  }

  atbus::adapter::loop_t *old_loop = conf_.bus_conf.ev_loop;

  FWLOGWARNING("============ start to load configure ============");
  // step 1. reset configure
  cfg_loader_.clear();
  yaml_loader_.clear();

  // step 2. load configures from file or environment variables
  std::unordered_set<std::string> loaded_files;
  std::list<std::string> pending_load_files;
  if (!conf_.conf_file.empty()) {
    pending_load_files.push_back(conf_.conf_file);
    FWLOGWARNING("============ load config file {} ============", conf_.conf_file);
  } else {
    FWLOGWARNING("============ config file empty ============");
  }
  if (!reload_all_configure_files(yaml_loader_, cfg_loader_, loaded_files, pending_load_files)) {
    print_help();
    return EN_ATAPP_ERR_LOAD_CONFIGURE_FILE;
  }

  // apply configure
  apply_configure();

  // prereload
  for (module_ptr_t &mod : modules_) {
    mod->prereload(conf_);
  }

  // Check configure
  if (0 == get_app_id() && get_app_name().empty()) {
    FWLOGERROR("Invalid configure file and can not load atapp id and name from environment");
    print_help();
    return EN_ATAPP_ERR_MISSING_CONFIGURE_FILE;
  }

  // reuse ev loop if not configued
  if (nullptr == conf_.bus_conf.ev_loop) {
    conf_.bus_conf.ev_loop = old_loop;
  }

  // step 5. if not in start mode, return
  if (mode_t::kStart != mode_) {
    return 0;
  }

  if (is_running()) {
    // step 6.1 reset log
    setup_log();

    // step 6.2 reset log for atbus
    for (int i = 0; i < conf_.log.category_size() && i < atfw::util::log::log_wrapper::categorize_t::MAX; ++i) {
      if (!bus_node_) {
        break;
      }

      int32_t log_index = conf_.log.category(i).index();
      if (UTIL_STRFUNC_STRCASE_CMP(conf_.log.category(i).name().c_str(), "atbus") != 0) {
        continue;
      }

      auto *logger = WLOG_GETCAT(log_index);
      if (nullptr == logger) {
        continue;
      }

      setup_logger(*bus_node_->get_logger(), conf_.log.level(), conf_.log.category(i));
    }

    // step 7.1 reload atbus configure
    if (bus_node_) {
      bus_node_->reload_crypto(
          conf_.bus_conf.crypto_key_exchange_type, conf_.bus_conf.crypto_key_refresh_interval,
          gsl::span<const atbus::protocol::ATBUS_CRYPTO_ALGORITHM_TYPE>(conf_.bus_conf.crypto_allow_algorithms));
      bus_node_->reload_compression(gsl::span<const atbus::protocol::ATBUS_COMPRESSION_ALGORITHM_TYPE>(
                                        conf_.bus_conf.compression_allow_algorithms),
                                    conf_.bus_conf.compression_level);
      bus_node_->reload_self_endpoint(
          conf_.bus_conf.scope, conf_.bus_conf.namespace_name, conf_.bus_conf.node_labels,
          gsl::span<const atbus::node::gateway_t>{conf_.bus_conf.gateway.data(), conf_.bus_conf.gateway.size()});
    }
    invoke_connectors(&atapp_connector_impl::reload);

    // step 7.2 if inited, let all modules reload
    stats_.module_reload.clear();
    stats_.module_reload.reserve(modules_.size());
    for (module_ptr_t &mod : modules_) {
      if (mod->is_enabled()) {
        std::chrono::system_clock::time_point previous_timepoint = std::chrono::system_clock::now();
        int res = mod->reload();
        std::chrono::system_clock::time_point current_timepoint = std::chrono::system_clock::now();
        stats_data_module_reload_t reload_stats;
        reload_stats.module = mod;
        reload_stats.cost = current_timepoint - previous_timepoint;
        reload_stats.result = res;
        stats_.module_reload.emplace_back(std::move(reload_stats));
        if (res < 0) {
          FWLOGERROR("load configure of {} failed", mod->name());
        }
      }
    }

    if (internal_module_service_discovery_) {
      internal_module_service_discovery_->set_maybe_update_keepalive_topology_value();
      internal_module_service_discovery_->set_maybe_update_keepalive_discovery_value();
    }
  }

  FWLOGWARNING("------------ load configure done ------------");
  return 0;
}

LIBATAPP_MACRO_API int app::prepare_fork(fork_mode mode, std::chrono::system_clock::time_point deadline) {
  if (is_fork_child()) {
    return EN_ATAPP_ERR_FORK_STATE;
  }

#if defined(__unix__) || defined(__APPLE__)
  if (mode != fork_mode::exec_child) {
    return EN_ATAPP_ERR_FORK_UNSUPPORTED;
  }
  if (!is_inited() || is_closing()) {
    return EN_ATAPP_ERR_FORK_STATE;
  }
  if (std::chrono::system_clock::now() >= deadline) {
    return EN_ATAPP_ERR_OPERATION_TIMEOUT;
  }
  return set_flag(flag_t::kForkPrepared, true) ? EN_ATAPP_ERR_FORK_STATE : 0;
#else
  (void)mode;
  (void)deadline;
  return EN_ATAPP_ERR_FORK_UNSUPPORTED;
#endif
}

LIBATAPP_MACRO_API int app::finish_fork(bool reinit_ev_loop) {
  if (reinit_ev_loop && ev_loop_ != nullptr && is_fork_child()) {
    uv_loop_fork(ev_loop_);
  }
#if defined(__unix__) || defined(__APPLE__)
  return set_flag(flag_t::kForkPrepared, false) ? 0 : EN_ATAPP_ERR_FORK_STATE;
#else
  return EN_ATAPP_ERR_FORK_UNSUPPORTED;
#endif
}

LIBATAPP_MACRO_API int app::stop() {
  if (check_flag(flag_t::kStoping)) {
    FWLOGWARNING("============= recall stop after some event action(s) finished =============");
  } else {
    FWLOGWARNING("============ receive stop signal and ready to stop all modules ============");
  }

  tick_timer_.last_stop_timepoint = tick_timer_.last_tick_timepoint;

  // step 1. set stop flag.
  // bool is_stoping = set_flag(flag_t::kStoping, true);
  set_flag(flag_t::kStoping, true);

  // step 2. stop libuv and return from uv_run
  // if (!is_stoping) {
  ev_loop_t *loop = get_evloop();
  if (bus_node_ && nullptr != loop) {
    uv_stop(loop);
  }
  // }
  return 0;
}

LIBATAPP_MACRO_API int app::tick() {
  if (check_flag(flag_t::kInTick)) {
    return 0;
  }
  flag_guard_t in_tick_guard(*this, flag_t::kInTick);

  int32_t active_count = 0;
  atfw::util::time::time_utility::update();
  // record start time point
  atfw::util::time::time_utility::raw_time_t start_tp = get_sys_now();
  atfw::util::time::time_utility::raw_time_t end_tp = start_tp;

  end_tp += conf_.timer_tick_round_timeout;

  bool first_round = true;
  do {
    tick_timer_.last_tick_timepoint = get_sys_now();
    active_count = 0;
    int res = 0;
    // step 1. proc available modules
    for (module_ptr_t &mod : modules_) {
      if (mod->is_enabled() && mod->is_actived()) {
        res = mod->tick();
        if (res < 0) {
          FWLOGERROR("module {} run tick and return {}", mod->name(), res);
        } else {
          active_count += res;
        }
      }
    }

    // step 2. proc atbus
    if (bus_node_ && ::atbus::node::state_t::kCreated != bus_node_->get_state()) {
      res = bus_node_->proc(tick_timer_.last_tick_timepoint);
      if (res < 0) {
        FWLOGERROR("atbus node run tick and return {}", res);
      } else {
        active_count += res;
      }
    }

    // 同一帧可能处理多轮事件。总线先收尾握手，连接器维护完成后再补发队列。
    if (first_round) {
      first_round = false;
      invoke_connectors(&atapp_connector_impl::tick);
    }

    // step 3. process internal events
    // This should be called at last, because it only concern time
    atfw::util::time::time_utility::update();
    active_count += process_internal_events(tick_timer_.last_tick_timepoint + conf_.timer_tick_interval);

    // step 4. process custom timers
    active_count += process_custom_timers();

    // only tick time less than tick interval will run loop again
    if (active_count > 0) {
      stats_.last_proc_event_count += static_cast<uint64_t>(active_count);
    }
    atfw::util::time::time_utility::update();
  } while (active_count > 0 && get_sys_now() < end_tp);

  if (!is_closing()) {
    check_endpoint_leaks();
  }

  ev_loop_t *loop = get_evloop();
  // if is stoping, quit loop every tick
  if (nullptr != loop) {
    if (check_flag(flag_t::kStoping)) {
      std::chrono::system_clock::duration stop_interval;
      protobuf_to_chrono_set_duration(stop_interval, conf_.origin.timer().stop_interval());
      std::chrono::system_clock::duration stop_offset =
          tick_timer_.last_tick_timepoint - tick_timer_.last_stop_timepoint;
      if ((stop_offset.count() > 0 && stop_offset > stop_interval) ||
          (stop_offset.count() < 0 && -stop_offset > stop_interval)) {
        tick_timer_.last_stop_timepoint = tick_timer_.last_tick_timepoint;
        uv_stop(loop);
      }
    }

    if (nullptr != tick_timer_.internal_break && tick_timer_.last_tick_timepoint >= *tick_timer_.internal_break) {
      tick_timer_.internal_break = nullptr;
      uv_stop(loop);
    }
  }

  // stat log
  do {
    time_t now_min = atfw::util::time::time_utility::get_sys_now() / atfw::util::time::time_utility::MINITE_SECONDS;
    if (now_min == stats_.last_checkpoint_min) {
      break;
    }

    time_t last_min = stats_.last_checkpoint_min;
    stats_.last_checkpoint_min = now_min;
    if (last_min + 1 == now_min) {
      uv_rusage_t last_usage;
      memcpy(&last_usage, &stats_.last_checkpoint_usage, sizeof(uv_rusage_t));
      if (0 != uv_getrusage(&stats_.last_checkpoint_usage)) {
        break;
      }
      auto offset_usr = stats_.last_checkpoint_usage.ru_utime.tv_sec - last_usage.ru_utime.tv_sec;
      auto offset_sys = stats_.last_checkpoint_usage.ru_stime.tv_sec - last_usage.ru_stime.tv_sec;
      offset_usr *= 1000000;
      offset_sys *= 1000000;
      offset_usr += stats_.last_checkpoint_usage.ru_utime.tv_usec - last_usage.ru_utime.tv_usec;
      offset_sys += stats_.last_checkpoint_usage.ru_stime.tv_usec - last_usage.ru_stime.tv_usec;

      std::pair<uint64_t, const char *> max_rss = make_size_showup(last_usage.ru_maxrss);
#ifdef WIN32
      FWLOGINFO("[STATISTICS]: {} CPU usage: user {:02.3}%, sys {:02.3}%, max rss: {}{}, page faults: {}",
                get_app_name(),
                offset_usr /
                    (static_cast<float>(atfw::util::time::time_utility::MINITE_SECONDS) * 10000.0f),  // usec and add %
                offset_sys /
                    (static_cast<float>(atfw::util::time::time_utility::MINITE_SECONDS) * 10000.0f),  // usec and add %
                max_rss.first, max_rss.second, last_usage.ru_majflt);
#else
      std::pair<uint64_t, const char *> ru_ixrss = make_size_showup(last_usage.ru_ixrss);
      std::pair<uint64_t, const char *> ru_idrss = make_size_showup(last_usage.ru_idrss);
      std::pair<uint64_t, const char *> ru_isrss = make_size_showup(last_usage.ru_isrss);
      FWLOGINFO(
          "[STATISTICS]: {} CPU usage: user {:02.3}%, sys {:02.3}%, max rss: {}{}, shared size: {}{}, unshared data "
          "size: "
          "{}{}, unshared "
          "stack size: {}{}, page faults: {}",
          get_app_name(),
          offset_usr /
              (static_cast<float>(atfw::util::time::time_utility::MINITE_SECONDS) * 10000.0f),  // usec and add %
          offset_sys /
              (static_cast<float>(atfw::util::time::time_utility::MINITE_SECONDS) * 10000.0f),  // usec and add %
          max_rss.first, max_rss.second, ru_ixrss.first, ru_ixrss.second, ru_idrss.first, ru_idrss.second,
          ru_isrss.first, ru_isrss.second, last_usage.ru_majflt);
      if (internal_module_service_discovery_) {
        const ::atframework::atapp::etcd_cluster::stats_t &current =
            internal_module_service_discovery_->get_raw_etcd_ctx().get_stats();
        FWLOGINFO(
            "\tetcd module(last minite): request count: {}, failed request: {}, continue failed: {}, success "
            "request: "
            "{}, continue success request {}",
            current.sum_create_requests - stats_.internal_etcd.sum_create_requests,
            current.sum_error_requests - stats_.internal_etcd.sum_error_requests,
            current.continue_error_requests - stats_.internal_etcd.continue_error_requests,
            current.sum_success_requests - stats_.internal_etcd.sum_success_requests,
            current.continue_success_requests - stats_.internal_etcd.continue_success_requests);
        FWLOGINFO(
            "\tetcd module(sum): request count: {}, failed request: {}, continue failed: {}, success request: "
            "{}, continue success request {}",
            current.sum_create_requests, current.sum_error_requests, current.continue_error_requests,
            current.sum_success_requests, current.continue_success_requests);
        stats_.internal_etcd = current;
      }

      FWLOGINFO("\tendpoint wake count: {}, by_id index size: {}, by_name index size: {}, waker size: {}",
                stats_.endpoint_wake_count, endpoint_index_by_id_.size(), endpoint_index_by_name_.size(),
                endpoint_waker_.size());
      stats_.endpoint_wake_count = 0;
#endif
    } else {
      uv_getrusage(&stats_.last_checkpoint_usage);
      if (internal_module_service_discovery_) {
        stats_.internal_etcd = internal_module_service_discovery_->get_raw_etcd_ctx().get_stats();
      }
    }

    if (nullptr != loop) {
      uv_stop(loop);
    }
  } while (false);

  return active_count;
}

LIBATAPP_MACRO_API app_id_t app::get_id() const noexcept { return conf_.id; }

LIBATAPP_MACRO_API app::ev_loop_t *app::get_evloop() { return ev_loop_; }

LIBATAPP_MACRO_API app_id_t app::convert_app_id_by_string(const char *id_in) const noexcept {
  return convert_app_id_by_string(id_in, conf_.id_mask);
}

LIBATAPP_MACRO_API std::string app::convert_app_id_to_string(app_id_t id_in, bool hex) const noexcept {
  return convert_app_id_to_string(id_in, conf_.id_mask, hex);
}

LIBATAPP_MACRO_API void app::add_module(module_ptr_t app_module) {
  if (this == app_module->owner_) {
    return;
  }

  assert(nullptr == app_module->owner_);
  if (nullptr == app_module->owner_) {
    modules_.push_back(std::move(app_module));
    modules_.back()->owner_ = this;
    modules_.back()->on_bind();
  }
}

LIBATAPP_MACRO_API atfw::util::cli::cmd_option_ci::ptr_type app::get_command_manager() {
  if (!cmd_handler_) {
    return cmd_handler_ = atfw::util::cli::cmd_option_ci::create();
  }

  return cmd_handler_;
}

LIBATAPP_MACRO_API atfw::util::cli::cmd_option::ptr_type app::get_option_manager() {
  if (!app_option_) {
    return app_option_ = atfw::util::cli::cmd_option::create();
  }

  return app_option_;
}

LIBATAPP_MACRO_API bool app::is_current_upgrade_mode() const noexcept { return conf_.upgrade_mode; }

LIBATAPP_MACRO_API atfw::util::network::http_request::curl_m_bind_ptr_t app::get_shared_curl_multi_context()
    const noexcept {
  return curl_multi_;
}

LIBATAPP_MACRO_API void app::set_app_version(const std::string &ver) {
  if (ver == conf_.app_version) {
    return;
  }

  if (internal_module_service_discovery_) {
    internal_module_service_discovery_->set_maybe_update_keepalive_topology_value();
    internal_module_service_discovery_->set_maybe_update_keepalive_discovery_value();
  }
  conf_.app_version = ver;
}

LIBATAPP_MACRO_API const std::string &app::get_app_version() const noexcept { return conf_.app_version; }

LIBATAPP_MACRO_API void app::set_build_version(const std::string &ver) { build_version_ = ver; }

LIBATAPP_MACRO_API const std::string &app::get_build_version() const noexcept {
  if (build_version_.empty()) {
    std::stringstream ss;
    if (get_app_version().empty()) {
      ss << "1.0.0.0 - based on libatapp " << LIBATAPP_VERSION << '\n';
    } else {
      ss << get_app_version() << " - based on libatapp " << LIBATAPP_VERSION << '\n';
    }

    const size_t key_padding = 20;

#ifdef __DATE__
    ss << std::setw(key_padding) << "Build Time: " << __DATE__;
#  ifdef __TIME__
    ss << " " << __TIME__;
#  endif
    ss << '\n';
#endif

#if defined(PROJECT_SCM_VERSION) || defined(PROJECT_SCM_NAME) || defined(PROJECT_SCM_BRANCH)
    ss << std::setw(key_padding) << "Build SCM:";
#  ifdef PROJECT_SCM_NAME
    ss << " " << PROJECT_SCM_NAME;
#  endif
#  ifdef PROJECT_SCM_BRANCH
    ss << " branch " << PROJECT_SCM_BRANCH;
#  endif
#  ifdef PROJECT_SCM_VERSION
    ss << " commit " << PROJECT_SCM_VERSION;
#  endif
#endif

#if defined(_MSC_VER)
    ss << std::setw(key_padding) << "Build Compiler: MSVC ";
#  ifdef _MSC_FULL_VER
    ss << _MSC_FULL_VER;
#  else
    ss << _MSC_VER;
#  endif

#  ifdef _MSVC_LANG
    ss << " with standard " << _MSVC_LANG;
#  endif
    ss << '\n';

#elif defined(__clang__) || defined(__GNUC__) || defined(__GNUG__)
    ss << std::setw(key_padding) << "Build Compiler: ";
#  if defined(__clang__)
    ss << "clang ";
#  else
    ss << "gcc ";
#  endif

#  if defined(__clang_version__)
    ss << __clang_version__;
#  elif defined(__VERSION__)
    ss << __VERSION__;
#  endif
#  if defined(__OPTIMIZE__)
    ss << " optimize level " << __OPTIMIZE__;
#  endif
#  if defined(__STDC_VERSION__)
    ss << " C standard " << __STDC_VERSION__;
#  endif
#  if defined(__cplusplus) && __cplusplus > 1
    ss << " C++ standard " << __cplusplus;
#  endif
    ss << '\n';
#endif

    build_version_ = ss.str();
  }

  return build_version_;
}

LIBATAPP_MACRO_API app_id_t app::get_app_id() const noexcept { return conf_.id; }

LIBATAPP_MACRO_API const std::string &app::get_app_name() const noexcept { return conf_.origin.name(); }

LIBATAPP_MACRO_API const std::string &app::get_app_identity() const noexcept { return conf_.origin.identity(); }

LIBATAPP_MACRO_API const std::string &app::get_type_name() const noexcept { return conf_.origin.type_name(); }

LIBATAPP_MACRO_API app_id_t app::get_type_id() const noexcept { return static_cast<app_id_t>(conf_.origin.type_id()); }

LIBATAPP_MACRO_API const std::string &app::get_hash_code() const noexcept { return conf_.hash_code; }

LIBATAPP_MACRO_API void app::enable_fallback_to_atbus_connector() { set_flag(flag_t::kDisableAtbusFallback, false); }

LIBATAPP_MACRO_API void app::disable_fallback_to_atbus_connector() { set_flag(flag_t::kDisableAtbusFallback, true); }

LIBATAPP_MACRO_API bool app::is_fallback_to_atbus_connector_enabled() const noexcept {
  return !check_flag(flag_t::kDisableAtbusFallback);
}

LIBATAPP_MACRO_API atfw::util::time::time_utility::raw_time_t app::get_last_tick_time() const noexcept {
  return tick_timer_.last_tick_timepoint;
}

LIBATAPP_MACRO_API atfw::util::time::time_utility::raw_time_t app::get_next_tick_time() const noexcept {
  return tick_timer_.last_tick_timepoint + conf_.timer_tick_interval;
}

LIBATAPP_MACRO_API atfw::util::time::time_utility::raw_time_t app::get_next_custom_timer_tick_time() const noexcept {
  return tick_timer_.last_tick_timepoint + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                               std::chrono::milliseconds{ATAPP_DEFAULT_CUSTOM_TIMER_TICK_MS});
}

LIBATAPP_MACRO_API atfw::util::config::ini_loader &app::get_configure_loader() { return cfg_loader_; }
LIBATAPP_MACRO_API const atfw::util::config::ini_loader &app::get_configure_loader() const noexcept {
  return cfg_loader_;
}

LIBATAPP_MACRO_API std::chrono::system_clock::duration app::get_configure_timer_interval() const noexcept {
  return conf_.timer_tick_interval;
}

LIBATAPP_MACRO_API int64_t app::get_configure_timer_reserve_permille() const noexcept {
  return conf_.timer_reserve_permille;
}

LIBATAPP_MACRO_API std::chrono::system_clock::duration app::get_configure_timer_reserve_tick() const noexcept {
  return conf_.timer_reserve_interval_tick;
}

LIBATAPP_MACRO_API app::yaml_conf_map_t &app::get_yaml_loaders() { return yaml_loader_; }
LIBATAPP_MACRO_API const app::yaml_conf_map_t &app::get_yaml_loaders() const noexcept { return yaml_loader_; }

LIBATAPP_MACRO_API void app::parse_configures_into(ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::Message &dst,
                                                   gsl::string_view configure_prefix_path,
                                                   gsl::string_view load_environemnt_prefix,
                                                   configure_key_set *existed_keys) const {
  configure_key_set autocomplete_default_values;
  if (nullptr == existed_keys) {
    existed_keys = &autocomplete_default_values;
  }
  if (!load_environemnt_prefix.empty()) {
    environment_loader_dump_to(load_environemnt_prefix, dst, existed_keys);
  }

  if (!configure_prefix_path.empty()) {
    atfw::util::config::ini_value::ptr_t cfg_value =
        cfg_loader_.get_root_node().get_child_by_path(configure_prefix_path);
    if (cfg_value) {
      ini_loader_dump_to(*cfg_value, dst, existed_keys);
    }
  } else {
    ini_loader_dump_to(cfg_loader_.get_root_node(), dst, existed_keys);
  }

  for (yaml_conf_map_t::const_iterator iter = yaml_loader_.begin(); iter != yaml_loader_.end(); ++iter) {
    for (size_t i = 0; i < iter->second.size(); ++i) {
      yaml_loader_dump_to(yaml_loader_get_child_by_path(iter->second[i], configure_prefix_path), dst, existed_keys);
    }
  }

  // Dump default values
  default_loader_dump_to(dst, *existed_keys);
}

LIBATAPP_MACRO_API void app::parse_log_configures_into(atapp::protocol::atapp_log &dst,
                                                       const std::vector<gsl::string_view> &configure_prefix_paths,
                                                       gsl::string_view load_environemnt_prefix,
                                                       configure_key_set *existed_keys) const noexcept {
  dst.Clear();
  configure_key_set autocomplete_default_values;
  if (nullptr == existed_keys) {
    existed_keys = &autocomplete_default_values;
  }
  if (!load_environemnt_prefix.empty()) {
    parse_environment_log_categories_into(dst, load_environemnt_prefix, existed_keys);
  }

  // load log configure - ini/conf
  parse_ini_log_categories_into(dst, configure_prefix_paths, existed_keys);

  // load log configure - yaml
  parse_yaml_log_categories_into(dst, configure_prefix_paths, existed_keys);

  std::sort(dst.mutable_category()->begin(), dst.mutable_category()->end(),
            [](const ::atframework::atapp::protocol::atapp_log_category &l,
               const ::atframework::atapp::protocol::atapp_log_category &r) { return l.index() < r.index(); });

  // Dump default values
  default_loader_dump_to(dst, *existed_keys);
}

LIBATAPP_MACRO_API const atapp::protocol::atapp_configure &app::get_origin_configure() const noexcept {
  return conf_.origin;
}

LIBATAPP_MACRO_API const atapp::protocol::atapp_log &app::get_log_configure() const noexcept { return conf_.log; }

LIBATAPP_MACRO_API const atapp::protocol::atapp_metadata &app::get_metadata() const noexcept { return conf_.metadata; }

LIBATAPP_MACRO_API uint64_t app::get_bus_inherited_labels_hash() const noexcept { return bus_inherited_labels_hash_; }

LIBATAPP_MACRO_API const atapp::protocol::atapp_runtime &app::get_runtime_configure() const noexcept {
  return conf_.runtime;
}

LIBATAPP_MACRO_API atapp::protocol::atapp_runtime &app::mutable_runtime_configure() { return conf_.runtime; }

LIBATAPP_MACRO_API void app::set_api_version(gsl::string_view value) {
  if (gsl::string_view(conf_.metadata.api_version().c_str(), conf_.metadata.api_version().size()) == value) {
    return;
  }

  if (internal_module_service_discovery_) {
    internal_module_service_discovery_->set_maybe_update_keepalive_discovery_metadata();
  }

  conf_.metadata.set_api_version(value.data(), value.size());
}

LIBATAPP_MACRO_API void app::set_kind(gsl::string_view value) {
  if (gsl::string_view(conf_.metadata.kind().c_str(), conf_.metadata.kind().size()) == value) {
    return;
  }

  if (internal_module_service_discovery_) {
    internal_module_service_discovery_->set_maybe_update_keepalive_discovery_metadata();
  }

  conf_.metadata.set_kind(value.data(), value.size());
}

LIBATAPP_MACRO_API void app::set_group(gsl::string_view value) {
  if (gsl::string_view(conf_.metadata.group().c_str(), conf_.metadata.group().size()) == value) {
    return;
  }

  if (internal_module_service_discovery_) {
    internal_module_service_discovery_->set_maybe_update_keepalive_discovery_metadata();
  }

  conf_.metadata.set_group(value.data(), value.size());
}

LIBATAPP_MACRO_API void app::set_metadata_scope(gsl::string_view value) {
  if (gsl::string_view(conf_.metadata.scope().c_str(), conf_.metadata.scope().size()) == value) {
    return;
  }

  if (internal_module_service_discovery_) {
    internal_module_service_discovery_->set_maybe_update_keepalive_discovery_metadata();
  }

  conf_.metadata.set_scope(value.data(), value.size());
}

LIBATAPP_MACRO_API void app::set_metadata_name(gsl::string_view value) {
  if (gsl::string_view(conf_.metadata.name().data(), conf_.metadata.name().size()) == value) {
    return;
  }

  if (internal_module_service_discovery_) {
    internal_module_service_discovery_->set_maybe_update_keepalive_discovery_metadata();
  }

  conf_.metadata.set_name(value.data(), value.size());
  conf_.runtime_pod_stateful_index = static_cast<int32_t>(atapp_pod_stateful_index::kUnset);
}

LIBATAPP_MACRO_API void app::set_metadata_namespace_name(gsl::string_view value) {
  if (gsl::string_view(conf_.metadata.namespace_name().c_str(), conf_.metadata.namespace_name().size()) == value) {
    return;
  }

  if (internal_module_service_discovery_) {
    internal_module_service_discovery_->set_maybe_update_keepalive_discovery_metadata();
  }

  conf_.metadata.set_namespace_name(value.data(), value.size());
}

LIBATAPP_MACRO_API void app::set_metadata_label(gsl::string_view key, gsl::string_view value) {
  if (key.empty()) {
    return;
  }

  auto *labels = conf_.metadata.mutable_labels();
  if (nullptr == labels) {
    return;
  }

  std::string key_string = static_cast<std::string>(key);
  auto iter = labels->find(key_string);
  if (iter != labels->end() && gsl::string_view(iter->second.c_str(), iter->second.size()) == value) {
    return;
  }

  if (internal_module_service_discovery_) {
    internal_module_service_discovery_->set_maybe_update_keepalive_discovery_metadata();
  }

  (*labels)[key_string] = static_cast<std::string>(value);
}

LIBATAPP_MACRO_API int32_t app::get_runtime_stateful_pod_index() const noexcept {
  if (static_cast<int32_t>(atapp_pod_stateful_index::kUnset) != conf_.runtime_pod_stateful_index) {
    return conf_.runtime_pod_stateful_index;
  }

  if (conf_.metadata.name().empty()) {
    return static_cast<int32_t>(atapp_pod_stateful_index::kInvalid);
  }

  const std::string &node_name = conf_.metadata.name();
  std::string::size_type find_res = node_name.rfind('-');
  if (find_res == std::string::npos || find_res + 1 >= node_name.size()) {
    const_cast<app *>(this)->conf_.runtime_pod_stateful_index =
        static_cast<int32_t>(atapp_pod_stateful_index::kInvalid);
  } else {
    ++find_res;
    for (std::string::size_type i = find_res; i < node_name.size(); ++i) {
      if (node_name[i] < '0' || node_name[i] > '9') {
        const_cast<app *>(this)->conf_.runtime_pod_stateful_index =
            static_cast<int32_t>(atapp_pod_stateful_index::kInvalid);
        return conf_.runtime_pod_stateful_index;
      }
    }

    const_cast<app *>(this)->conf_.runtime_pod_stateful_index =
        atfw::util::string::to_int<int32_t>(node_name.c_str() + find_res);
  }

  return conf_.runtime_pod_stateful_index;
}

LIBATAPP_MACRO_API const atapp::protocol::atapp_area &app::get_area() const noexcept { return conf_.origin.area(); }

LIBATAPP_MACRO_API atapp::protocol::atapp_area &app::mutable_area() {
  if (internal_module_service_discovery_) {
    internal_module_service_discovery_->set_maybe_update_keepalive_discovery_area();
  }
  return *conf_.origin.mutable_area();
}

LIBATAPP_MACRO_API atfw::util::time::time_utility::raw_time_t::duration app::get_configure_message_timeout()
    const noexcept {
  const google::protobuf::Duration &dur = conf_.origin.timer().message_timeout();
  if (dur.seconds() <= 0 && dur.nanos() <= 0) {
    return std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds(8));
  }

  atfw::util::time::time_utility::raw_time_t::duration ret =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds(dur.seconds()));
  ret += std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::nanoseconds(dur.nanos()));
  return ret;
}

std::chrono::system_clock::duration app::get_configure_idle_proxy_timeout() const noexcept {
  std::chrono::system_clock::duration timeout{};
  protobuf_to_chrono_set_duration(timeout, conf_.origin.bus().idle_proxy_timeout());
  return timeout > std::chrono::system_clock::duration::zero() ? timeout : std::chrono::seconds(2);
}

LIBATAPP_MACRO_API void app::pack(atapp::protocol::atapp_topology_info &out) const {
  out.set_id(get_app_id());
  out.set_name(get_app_name());
  out.set_pid(atbus::node::get_pid());
  out.set_hostname(atbus::node::get_hostname());
  out.set_identity(get_app_identity());
  out.set_version(get_app_version());

  const auto *upstream = bus_node_ ? bus_node_->get_upstream_endpoint() : nullptr;
  if (upstream != nullptr) {
    out.set_upstream_id(upstream->get_id());
  }

  if (conf_.origin.bus().topology().has_data()) {
    *out.mutable_data() = conf_.origin.bus().topology().data();
  }
}

LIBATAPP_MACRO_API void app::pack(atapp::protocol::atapp_discovery &out) const {
  out.set_id(get_app_id());
  out.set_name(get_app_name());
  out.set_hostname(atbus::node::get_hostname());
  out.set_pid(atbus::node::get_pid());
  out.set_identity(get_app_identity());

  out.set_hash_code(get_hash_code());
  out.set_type_id(get_type_id());
  out.set_type_name(get_type_name());
  if (conf_.origin.has_area()) {
    out.mutable_area()->CopyFrom(conf_.origin.area());
  }
  out.set_version(get_app_version());
  out.mutable_gateways()->Reserve(conf_.origin.bus().gateways().size());
  for (int i = 0; i < conf_.origin.bus().gateways().size(); ++i) {
    atapp::protocol::atapp_gateway *gateway = out.add_gateways();
    if (nullptr != gateway) {
      gateway->CopyFrom(conf_.origin.bus().gateways(i));
    }
  }
  out.mutable_runtime()->set_stateful_pod_index(get_runtime_stateful_pod_index());

  out.mutable_metadata()->CopyFrom(get_metadata());

  if (bus_node_) {
    out.mutable_listen()->Reserve(static_cast<int>(bus_node_->get_listen_list().size()));
    // std::list<std::string>
    for (const auto &addr : bus_node_->get_listen_list()) {
      out.add_listen(addr.address);
    }
    out.set_atbus_protocol_version(bus_node_->get_protocol_version());
    out.set_atbus_protocol_min_version(bus_node_->get_protocol_minimal_version());
  } else {
    out.mutable_listen()->Reserve(conf_.origin.bus().listen().size());
    for (int i = 0; i < conf_.origin.bus().listen().size(); ++i) {
      out.add_listen(conf_.origin.bus().listen(i));
    }
    out.set_atbus_protocol_version(atbus::protocol::ATBUS_PROTOCOL_VERSION);
    out.set_atbus_protocol_min_version(atbus::protocol::ATBUS_PROTOCOL_MINIMAL_VERSION);
  }
}

LIBATAPP_MACRO_API const std::shared_ptr<::atframework::atapp::service_discovery_module> &
app::get_service_discovery_module() const noexcept {
  return internal_module_service_discovery_;
}

LIBATAPP_MACRO_API const std::shared_ptr<::atframework::atapp::worker_pool_module> &app::get_worker_pool_module()
    const noexcept {
  return internal_module_worker_pool_;
}

LIBATAPP_MACRO_API const etcd_discovery_set &app::get_global_discovery() const noexcept {
  if (internal_module_service_discovery_) {
    return internal_module_service_discovery_->get_global_discovery();
  }

  return internal_empty_discovery_set_;
}

LIBATAPP_MACRO_API atbus::topology_peer::ptr_t app::get_topology_peer(atbus::bus_id_t id) const noexcept {
  const atbus::topology_registry::ptr_t &registry = get_topology_registry();
  if (registry) {
    return registry->get_peer(id);
  }

  return nullptr;
}

LIBATAPP_MACRO_API const atbus::topology_registry::ptr_t &app::get_topology_registry() const noexcept {
  if (bus_node_ && bus_node_->get_topology_registry()) {
    return bus_node_->get_topology_registry();
  }

  static atbus::topology_registry::ptr_t empty_registry;
  return empty_registry;
}

LIBATAPP_MACRO_API atbus::topology_relation_type app::get_topology_relation(
    atbus::bus_id_t id, atbus::topology_peer::ptr_t *next_hop_peer) const noexcept {
  if (bus_node_) {
    return bus_node_->get_topology_relation(id, next_hop_peer);
  }

  if (nullptr != next_hop_peer) {
    *next_hop_peer = nullptr;
  }

  return atbus::topology_relation_type::kInvalid;
}

LIBATAPP_MACRO_API const atbus::topology_policy_rule &app::get_topology_policy_rule() const noexcept {
  if (atbus_connector_) {
    return atbus_connector_->get_topology_policy_rule();
  }

  static atbus::topology_policy_rule empty_rule;
  return empty_rule;
}

LIBATAPP_MACRO_API uint32_t app::get_address_type(const std::string &address) const noexcept {
  uint32_t ret = static_cast<uint32_t>(address_type_t::kNone);

  atbus::channel::channel_address_t addr;
  atbus::channel::make_address(address, addr);
  std::transform(addr.scheme.begin(), addr.scheme.end(), addr.scheme.begin(), ::atfw::util::string::tolower<char>);

  connector_protocol_map_t::mapped_type connector_protocol = nullptr;
  {
    std::lock_guard<std::recursive_mutex> lock_guard{connectors_lock_};
    connector_protocol_map_t::const_iterator iter = connector_protocols_.find(addr.scheme);
    if (iter == connector_protocols_.end()) {
      return ret;
    }

    if (!iter->second) {
      return ret;
    }

    connector_protocol = iter->second;
  }

  return connector_protocol->get_address_type(addr);
}

LIBATAPP_MACRO_API etcd_discovery_node::ptr_t app::get_discovery_node_by_id(uint64_t id) const noexcept {
  if (!internal_module_service_discovery_) {
    return nullptr;
  }

  return internal_module_service_discovery_->get_global_discovery().get_node_by_id(id);
}

LIBATAPP_MACRO_API etcd_discovery_node::ptr_t app::get_discovery_node_by_name(const std::string &name) const noexcept {
  if (!internal_module_service_discovery_) {
    return nullptr;
  }

  return internal_module_service_discovery_->get_global_discovery().get_node_by_name(name);
}

LIBATAPP_MACRO_API void app::produce_tick_timer_compensation(std::chrono::system_clock::duration tick_cost) noexcept {
  if (tick_cost <= conf_.timer_reserve_interval_tick) {
    tick_timer_.tick_compensation += conf_.timer_reserve_interval_min;
    return;
  }

  int64_t reserve_permille = conf_.timer_reserve_permille;
  if (reserve_permille < 0) {
    reserve_permille = 1;
  } else if (reserve_permille >= 1000) {
    reserve_permille = 999;
  }

  tick_timer_.tick_compensation += std::chrono::system_clock::duration{
      (tick_cost - conf_.timer_reserve_interval_tick).count() * reserve_permille / (1000 - reserve_permille)};
}

LIBATAPP_MACRO_API uint64_t app::consume_tick_timer_compensation() noexcept {
  // This interval will be rounded up to the system clock granularity
  if (tick_clock_granularity_ <= std::chrono::milliseconds::zero()) {
    tick_clock_granularity_ = get_default_system_clock_granularity();
  }

  if (tick_timer_.tick_compensation > tick_clock_granularity_) {
    auto ret = std::chrono::duration_cast<std::chrono::milliseconds>(tick_timer_.tick_compensation).count();
    if UTIL_UNLIKELY_CONDITION (tick_timer_.tick_compensation > conf_.timer_reserve_interval_max) {
      tick_timer_.tick_compensation = std::chrono::system_clock::duration::zero();
      ret = std::chrono::duration_cast<std::chrono::milliseconds>(conf_.timer_reserve_interval_max).count();
    } else {
      tick_timer_.tick_compensation -= std::chrono::milliseconds{ret};
    }
    return static_cast<uint64_t>(ret);
  }

  return 0;
}

LIBATAPP_MACRO_API int32_t app::listen(const std::string &address) {
  atbus::channel::channel_address_t addr;
  atbus::channel::make_address(address, addr);
  std::transform(addr.scheme.begin(), addr.scheme.end(), addr.scheme.begin(), ::atfw::util::string::tolower<char>);

  connector_protocol_map_t::mapped_type connector_protocol = nullptr;
  {
    std::lock_guard<std::recursive_mutex> lock(connectors_lock_);
    connector_protocol_map_t::const_iterator iter = connector_protocols_.find(addr.scheme);
    if (iter == connector_protocols_.end()) {
      return EN_ATBUS_ERR_CHANNEL_NOT_SUPPORT;
    }

    if (!iter->second) {
      return EN_ATBUS_ERR_CHANNEL_NOT_SUPPORT;
    }
    connector_protocol = iter->second;
  }

  return connector_protocol->on_start_listen(addr);
}

LIBATAPP_MACRO_API int32_t app::send_message(uint64_t target_node_id, int32_t type, gsl::span<const unsigned char> data,
                                             uint64_t *msg_sequence, const atapp::protocol::atapp_metadata *metadata) {
  if (!check_flag(flag_t::kInitialized)) {
    return EN_ATAPP_ERR_NOT_INITED;
  }

  // Find from cache
  do {
    atapp_endpoint *cache = get_endpoint(target_node_id);
    if (nullptr == cache && target_node_id == get_app_id()) {
      cache = auto_mutable_self_endpoint().get();
    }

    if (nullptr == cache) {
      break;
    }

    if (!cache->has_connection_handle()) {
      auto discovery = cache->get_discovery();
      if (discovery != nullptr) {
        return send_message(discovery, type, data, msg_sequence, metadata);
      }
    }

    int32_t ret = 0;
    if (nullptr != msg_sequence) {
      ret = cache->push_forward_message(type, *msg_sequence, data, metadata);
    } else {
      uint64_t msg_seq = 0;
      ret = cache->push_forward_message(type, msg_seq, data, metadata);
    }
    return ret;
  } while (false);

  // 仅有拓扑时无法选择连接器。交由调用方在 discovery 到达后重发，不创建空端点。
  auto node = get_discovery_node_by_id(target_node_id);
  if (!node) {
    return EN_ATBUS_ERR_ATNODE_NOT_FOUND;
  }
  return send_message(node, type, data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message(const std::string &target_node_name, int32_t type,
                                             gsl::span<const unsigned char> data, uint64_t *msg_sequence,
                                             const atapp::protocol::atapp_metadata *metadata) {
  if (!check_flag(flag_t::kInitialized)) {
    return EN_ATAPP_ERR_NOT_INITED;
  }

  do {
    atapp_endpoint *cache = get_endpoint(target_node_name);
    if (nullptr == cache && target_node_name == get_app_name()) {
      cache = auto_mutable_self_endpoint().get();
    }

    if (nullptr == cache) {
      break;
    }

    if (!cache->has_connection_handle()) {
      auto discovery = cache->get_discovery();
      if (discovery != nullptr) {
        return send_message(discovery, type, data, msg_sequence, metadata);
      }
    }

    int32_t ret = 0;
    if (nullptr != msg_sequence) {
      ret = cache->push_forward_message(type, *msg_sequence, data, metadata);
    } else {
      uint64_t msg_seq = 0;
      ret = cache->push_forward_message(type, msg_seq, data, metadata);
    }
    return ret;
  } while (false);

  // Try to create endpoint from discovery
  if (!internal_module_service_discovery_) {
    return EN_ATAPP_ERR_DISCOVERY_DISABLED;
  }

  etcd_discovery_node::ptr_t node =
      internal_module_service_discovery_->get_global_discovery().get_node_by_name(target_node_name);
  if (!node) {
    return EN_ATBUS_ERR_ATNODE_NOT_FOUND;
  }

  return send_message(node, type, data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message(const etcd_discovery_node::ptr_t &target_node_discovery, int32_t type,
                                             gsl::span<const unsigned char> data, uint64_t *msg_sequence,
                                             const atapp::protocol::atapp_metadata *metadata) {
  if (!check_flag(flag_t::kInitialized)) {
    return EN_ATAPP_ERR_NOT_INITED;
  }

  if (!target_node_discovery) {
    return EN_ATBUS_ERR_PARAMS;
  }

  atapp_endpoint::ptr_t cache = mutable_endpoint(target_node_discovery);
  if (!cache) {
    return EN_ATBUS_ERR_ATNODE_NOT_FOUND;
  }

  int32_t ret = 0;
  if (nullptr != msg_sequence) {
    ret = cache->push_forward_message(type, *msg_sequence, data, metadata);
  } else {
    uint64_t msg_seq = 0;
    ret = cache->push_forward_message(type, msg_seq, data, metadata);
  }
  return ret;
}

LIBATAPP_MACRO_API int32_t app::send_message_by_consistent_hash(gsl::span<const unsigned char> hash_buf, int32_t type,
                                                                gsl::span<const unsigned char> data,
                                                                uint64_t *msg_sequence,
                                                                const atapp::protocol::atapp_metadata *metadata) {
  if (!internal_module_service_discovery_) {
    return EN_ATAPP_ERR_DISCOVERY_DISABLED;
  }

  return send_message_by_consistent_hash(internal_module_service_discovery_->get_global_discovery(), hash_buf, type,
                                         data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_consistent_hash(uint64_t hash_key, int32_t type,
                                                                gsl::span<const unsigned char> data,
                                                                uint64_t *msg_sequence,
                                                                const atapp::protocol::atapp_metadata *metadata) {
  if (!internal_module_service_discovery_) {
    return EN_ATAPP_ERR_DISCOVERY_DISABLED;
  }

  return send_message_by_consistent_hash(internal_module_service_discovery_->get_global_discovery(), hash_key, type,
                                         data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_consistent_hash(int64_t hash_key, int32_t type,
                                                                gsl::span<const unsigned char> data,
                                                                uint64_t *msg_sequence,
                                                                const atapp::protocol::atapp_metadata *metadata) {
  if (!internal_module_service_discovery_) {
    return EN_ATAPP_ERR_DISCOVERY_DISABLED;
  }

  return send_message_by_consistent_hash(internal_module_service_discovery_->get_global_discovery(), hash_key, type,
                                         data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_consistent_hash(const std::string &hash_key, int32_t type,
                                                                gsl::span<const unsigned char> data,
                                                                uint64_t *msg_sequence,
                                                                const atapp::protocol::atapp_metadata *metadata) {
  if (!internal_module_service_discovery_) {
    return EN_ATAPP_ERR_DISCOVERY_DISABLED;
  }

  return send_message_by_consistent_hash(internal_module_service_discovery_->get_global_discovery(), hash_key, type,
                                         data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_random(int32_t type, gsl::span<const unsigned char> data,
                                                       uint64_t *msg_sequence,
                                                       const atapp::protocol::atapp_metadata *metadata) {
  if (!internal_module_service_discovery_) {
    return EN_ATAPP_ERR_DISCOVERY_DISABLED;
  }

  return send_message_by_random(internal_module_service_discovery_->get_global_discovery(), type, data, msg_sequence,
                                metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_round_robin(int32_t type, gsl::span<const unsigned char> data,
                                                            uint64_t *msg_sequence,
                                                            const atapp::protocol::atapp_metadata *metadata) {
  if (!internal_module_service_discovery_) {
    return EN_ATAPP_ERR_DISCOVERY_DISABLED;
  }

  return send_message_by_round_robin(internal_module_service_discovery_->get_global_discovery(), type, data,
                                     msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_consistent_hash(const etcd_discovery_set &discovery_set,
                                                                gsl::span<const unsigned char> hash_buf, int32_t type,
                                                                gsl::span<const unsigned char> data,
                                                                uint64_t *msg_sequence,
                                                                const atapp::protocol::atapp_metadata *metadata) {
  etcd_discovery_node::ptr_t node = discovery_set.get_node_by_consistent_hash(hash_buf, metadata);
  if (!node) {
    return EN_ATBUS_ERR_ATNODE_NOT_FOUND;
  }

  return send_message(node, type, data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_consistent_hash(const etcd_discovery_set &discovery_set,
                                                                uint64_t hash_key, int32_t type,
                                                                gsl::span<const unsigned char> data,
                                                                uint64_t *msg_sequence,
                                                                const atapp::protocol::atapp_metadata *metadata) {
  etcd_discovery_node::ptr_t node = discovery_set.get_node_by_consistent_hash(hash_key, metadata);
  if (!node) {
    return EN_ATBUS_ERR_ATNODE_NOT_FOUND;
  }

  return send_message(node, type, data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_consistent_hash(const etcd_discovery_set &discovery_set,
                                                                int64_t hash_key, int32_t type,
                                                                gsl::span<const unsigned char> data,
                                                                uint64_t *msg_sequence,
                                                                const atapp::protocol::atapp_metadata *metadata) {
  etcd_discovery_node::ptr_t node = discovery_set.get_node_by_consistent_hash(hash_key, metadata);
  if (!node) {
    return EN_ATBUS_ERR_ATNODE_NOT_FOUND;
  }

  return send_message(node, type, data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_consistent_hash(const etcd_discovery_set &discovery_set,
                                                                const std::string &hash_key, int32_t type,
                                                                gsl::span<const unsigned char> data,
                                                                uint64_t *msg_sequence,
                                                                const atapp::protocol::atapp_metadata *metadata) {
  etcd_discovery_node::ptr_t node = discovery_set.get_node_by_consistent_hash(hash_key, metadata);
  if (!node) {
    return EN_ATBUS_ERR_ATNODE_NOT_FOUND;
  }

  return send_message(node, type, data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_random(const etcd_discovery_set &discovery_set, int32_t type,
                                                       gsl::span<const unsigned char> data, uint64_t *msg_sequence,
                                                       const atapp::protocol::atapp_metadata *metadata) {
  etcd_discovery_node::ptr_t node = discovery_set.get_node_by_random(metadata);
  if (!node) {
    return EN_ATBUS_ERR_ATNODE_NOT_FOUND;
  }

  return send_message(node, type, data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API int32_t app::send_message_by_round_robin(const etcd_discovery_set &discovery_set, int32_t type,
                                                            gsl::span<const unsigned char> data, uint64_t *msg_sequence,
                                                            const atapp::protocol::atapp_metadata *metadata) {
  etcd_discovery_node::ptr_t node = discovery_set.get_node_by_round_robin(metadata);
  if (!node) {
    return EN_ATBUS_ERR_ATNODE_NOT_FOUND;
  }

  return send_message(node, type, data, msg_sequence, metadata);
}

LIBATAPP_MACRO_API bool app::add_log_sink_maker(gsl::string_view name, log_sink_maker::log_reg_t fn) {
  std::string key{name.data(), name.size()};
  if (log_reg_.end() != log_reg_.find(key)) {
    return false;
  }

  log_reg_[key] = std::move(fn);
  return true;
}

LIBATAPP_MACRO_API void app::set_evt_on_forward_request(callback_fn_on_forward_request_t fn) {
  evt_on_forward_request_ = std::move(fn);
}
LIBATAPP_MACRO_API void app::set_evt_on_forward_response(callback_fn_on_forward_response_t fn) {
  evt_on_forward_response_ = std::move(fn);
}
LIBATAPP_MACRO_API void app::set_evt_on_app_connected(callback_fn_on_connected_t fn) {
  evt_on_app_connected_ = std::move(fn);
}

LIBATAPP_MACRO_API void app::set_evt_on_app_disconnected(callback_fn_on_disconnected_t fn) {
  evt_on_app_disconnected_ = std::move(fn);
}
LIBATAPP_MACRO_API void app::set_evt_on_all_module_inited(callback_fn_on_all_module_inited_t fn) {
  evt_on_all_module_inited_ = std::move(fn);
}
LIBATAPP_MACRO_API void app::set_evt_on_all_module_cleaned(callback_fn_on_all_module_cleaned_t fn) {
  evt_on_all_module_cleaned_ = std::move(fn);
}
LIBATAPP_MACRO_API app::callback_fn_on_finally_handle app::add_evt_on_finally(callback_fn_on_finally_t fn) {
  if (!fn) {
    return evt_on_finally_.end();
  }

  return evt_on_finally_.emplace(evt_on_finally_.end(), std::move(fn));
}

LIBATAPP_MACRO_API void app::remove_evt_on_finally(callback_fn_on_finally_handle &handle) {
  if (handle == evt_on_finally_.end()) {
    return;
  }

  evt_on_finally_.erase(handle);
  handle = evt_on_finally_.end();
}

LIBATAPP_MACRO_API void app::clear_evt_on_finally() { evt_on_finally_.clear(); }

LIBATAPP_MACRO_API const app::callback_fn_on_forward_request_t &app::get_evt_on_forward_request() const noexcept {
  return evt_on_forward_request_;
}
LIBATAPP_MACRO_API const app::callback_fn_on_forward_response_t &app::get_evt_on_forward_response() const noexcept {
  return evt_on_forward_response_;
}
LIBATAPP_MACRO_API const app::callback_fn_on_connected_t &app::get_evt_on_app_connected() const noexcept {
  return evt_on_app_connected_;
}
LIBATAPP_MACRO_API const app::callback_fn_on_disconnected_t &app::get_evt_on_app_disconnected() const noexcept {
  return evt_on_app_disconnected_;
}
LIBATAPP_MACRO_API const app::callback_fn_on_all_module_inited_t &app::get_evt_on_all_module_inited() const noexcept {
  return evt_on_all_module_inited_;
}
LIBATAPP_MACRO_API const app::callback_fn_on_all_module_cleaned_t &app::get_evt_on_all_module_cleaned() const noexcept {
  return evt_on_all_module_cleaned_;
}

LIBATAPP_MACRO_API bool app::add_endpoint_waker(atfw::util::time::time_utility::raw_time_t wakeup_time,
                                                const atapp_endpoint::weak_ptr_t &ep_watcher,
                                                atfw::util::time::time_utility::raw_time_t previous_time) {
  if (is_closing()) {
    return false;
  }

  atapp_endpoint *ep_ptr = ep_watcher.lock().get();
  endpoint_waker_[std::pair<atfw::util::time::time_utility::raw_time_t, atapp_endpoint *>(wakeup_time, ep_ptr)] =
      endpoint_waker_t{ep_watcher, false};
  if (previous_time > wakeup_time) {
    endpoint_waker_.erase(
        std::pair<atfw::util::time::time_utility::raw_time_t, atapp_endpoint *>(previous_time, ep_ptr));
  }
  return true;
}

LIBATAPP_MACRO_API void app::remove_endpoint(uint64_t by_id) {
  endpoint_index_by_id_t::const_iterator iter_id = endpoint_index_by_id_.find(by_id);
  if (iter_id == endpoint_index_by_id_.end()) {
    return;
  }

  atapp_endpoint::ptr_t res = iter_id->second;
  endpoint_index_by_id_.erase(iter_id);

  const std::string *name = nullptr;
  if (res) {
    name = &res->get_name();
  }
  if (nullptr != name && !name->empty()) {
    endpoint_index_by_name_t::const_iterator iter_name = endpoint_index_by_name_.find(*name);
    if (iter_name != endpoint_index_by_name_.end() && iter_name->second == res) {
      endpoint_index_by_name_.erase(iter_name);
    }
  }

  if (res) {
    atapp_endpoint::internal_accessor::close(*res);
  }
  // RAII destruction of res
}

LIBATAPP_MACRO_API void app::remove_endpoint(const std::string &by_name) {
  endpoint_index_by_name_t::const_iterator iter_name = endpoint_index_by_name_.find(by_name);
  if (iter_name == endpoint_index_by_name_.end()) {
    return;
  }

  atapp_endpoint::ptr_t res = iter_name->second;
  endpoint_index_by_name_.erase(iter_name);

  uint64_t id = 0;
  if (res) {
    id = res->get_id();
  }
  if (id != 0) {
    endpoint_index_by_id_t::const_iterator iter_id = endpoint_index_by_id_.find(id);
    if (iter_id != endpoint_index_by_id_.end() && iter_id->second == res) {
      endpoint_index_by_id_.erase(iter_id);
    }
  }

  if (res) {
    atapp_endpoint::internal_accessor::close(*res);
  }
  // RAII destruction of res
}

LIBATAPP_MACRO_API void app::remove_endpoint(const atapp_endpoint::ptr_t &enpoint) {
  if (!enpoint) {
    return;
  }

  {
    uint64_t id = enpoint->get_id();
    if (id != 0) {
      endpoint_index_by_id_t::const_iterator iter_id = endpoint_index_by_id_.find(id);
      if (iter_id != endpoint_index_by_id_.end() && iter_id->second == enpoint) {
        endpoint_index_by_id_.erase(iter_id);
      }
    }
  }

  {
    const std::string &name = enpoint->get_name();
    if (!name.empty()) {
      endpoint_index_by_name_t::const_iterator iter_name = endpoint_index_by_name_.find(name);
      if (iter_name != endpoint_index_by_name_.end() && iter_name->second == enpoint) {
        endpoint_index_by_name_.erase(iter_name);
      }
    }
  }

  // 取消回调可能释放调用方传入的最后一个强引用。
  auto keep_alive = enpoint;
  atapp_endpoint::internal_accessor::close(*keep_alive);
}

atapp_endpoint::ptr_t app::update_endpoint_indexes(const atapp::protocol::atapp_discovery &info, bool create) {
  const auto id = info.id();
  const auto &name = info.name();
  auto by_id = 0 == id ? endpoint_index_by_id_.end() : endpoint_index_by_id_.find(id);
  auto by_name = name.empty() ? endpoint_index_by_name_.end() : endpoint_index_by_name_.find(name);
  atapp_endpoint::ptr_t ret;
  if (by_id != endpoint_index_by_id_.end()) {
    ret = by_id->second;
    if (by_name != endpoint_index_by_name_.end() && by_name->second == ret) {
      return ret;
    }
    // 更新 discovery 前移除旧名称，不能误删已被其他 ID 接管的索引。
    if (!ret->get_name().empty() && ret->get_name() != name) {
      auto old = endpoint_index_by_name_.find(ret->get_name());
      if (old != endpoint_index_by_name_.end() && old->second == ret) {
        endpoint_index_by_name_.erase(old);
      }
    }
  } else if (by_name != endpoint_index_by_name_.end() && 0 == by_name->second->get_id()) {
    ret = by_name->second;
  } else if (create) {
    ret = atapp_endpoint::create(*this);
  }
  // 同名换 ID 只转移名称。旧端点和待发队列仍按原 ID 处理，PUT 不主动建连。
  if (ret != nullptr && 0 != id && by_id == endpoint_index_by_id_.end()) {
    endpoint_index_by_id_.emplace(id, ret);
  }
  // 旧端点回收后，调用方仍可能持有旧 discovery。重建时只按旧 ID 缓存，名称归当前注册的实例。
  if (create && id != 0 && !name.empty()) {
    auto current = get_discovery_node_by_name(name);
    if (current && current->get_discovery_info().id() != 0 && current->get_discovery_info().id() != id) {
      atapp_endpoint::internal_accessor::defer_replaced_endpoint(*ret);
      return ret;
    }
  }
  if (by_name != endpoint_index_by_name_.end()) {
    // 同名替换时旧 ID 可能收不到 DELETE，给其他 watcher 的增量更新留一个 GC 周期。
    if (by_name->second != ret && by_name->second->get_id() != 0) {
      atapp_endpoint::internal_accessor::defer_replaced_endpoint(*by_name->second);
    }
    if (ret != nullptr) {
      by_name->second = ret;
    } else {
      endpoint_index_by_name_.erase(by_name);
    }
  } else if (ret != nullptr && !name.empty()) {
    endpoint_index_by_name_.emplace(name, ret);
  }
  return ret;
}

atapp_endpoint::ptr_t app::index_endpoint(const etcd_discovery_node::ptr_t &discovery, bool create,
                                          bool route_changed) {
  const auto id = discovery->get_discovery_info().id();
  const auto &name = discovery->get_discovery_info().name();
  atapp_endpoint::ptr_t ret;
  if (create && id != 0) {
    auto by_id = endpoint_index_by_id_.find(id);
    const bool same_node = by_id != endpoint_index_by_id_.end() && by_id->second->get_discovery() == discovery;
    if (same_node || (by_id != endpoint_index_by_id_.end() && by_id->second->get_name() == name)) {
      // 旧 ID 重连不能覆盖同名新实例的索引。
      ret = by_id->second;
    }
    if (!ret || (!same_node && discovery->get_version().modify_revision > 0)) {
      // 跨 context 的版本不可比较，使用该 ID 当前的注册信息。
      auto current = get_discovery_node_by_id(id);
      if (current && current != discovery &&
          (current->get_discovery_info().name() != name ||
           (discovery->get_version().modify_revision > 0 &&
            (current->get_context_addr() != discovery->get_context_addr() ||
             current->get_version().modify_revision > discovery->get_version().modify_revision)))) {
        return index_endpoint(current, true);
      }
    }
  }
  if (!ret) {
    ret = update_endpoint_indexes(discovery->get_discovery_info(), create);
  }
  if (ret != nullptr) {
    // 先按旧名称维护索引，再应用 discovery。只有显式 PUT 才能通知原地更新的无版本节点。
    atapp_endpoint::internal_accessor::refresh_discovery(*ret, discovery, !create, route_changed);
  }
  return ret;
}

LIBATAPP_MACRO_API atapp_endpoint::ptr_t app::mutable_endpoint(const etcd_discovery_node::ptr_t &node) {
  if (is_closing() || !node) {
    return nullptr;
  }
  auto ret = index_endpoint(node, true);

  // A cached endpoint can outlive its last handle. on_start_connect may send again before bind.
  if (ret && !ret->has_connection_handle()) {
    if (!atapp_endpoint::internal_accessor::begin_connect(*ret, get_tick_or_sys_time())) {
      return ret;
    }
    auto guard = gsl::finally([&]() { atapp_endpoint::internal_accessor::end_connect(*ret); });
    ret->add_waker(get_next_tick_time());
    const auto handle = std::make_shared<atapp_connection_handle>();

    // 按 ID 解析出的当前注册可能比调用方传入的快照更新。绑定期间持有该快照，允许回调重入。
    auto discovery = ret->get_discovery();
    const auto &info = discovery->get_discovery_info();
    bool is_loopback =
        (0 == info.id() || info.id() == get_app_id()) && (info.name().empty() || info.name() == get_app_name());

    // Check loopback
    if (handle.use_count() == 1 && loopback_connector_ && is_loopback) {
      atbus::channel::channel_address_t addr;
      atbus::channel::make_address("loopback://", get_app_name(), 0, addr);
      int res = loopback_connector_->on_start_connect(*discovery, *ret, addr, handle);
      if (0 == res && handle.use_count() > 1) {
        atapp_connector_bind_helper::bind(*handle, *loopback_connector_, false);
        atapp_endpoint_bind_helper::bind(*handle, *ret);

        FWLOGINFO("atapp endpoint {}({}) connect loopback connector success and use handle {}", ret->get_id(),
                  ret->get_name(), addr.address, reinterpret_cast<const void *>(handle.get()));
      } else {
        FWLOGINFO("atapp endpoint {}({}) skip loopback connector with handle {}, connect result {}", ret->get_id(),
                  ret->get_name(), addr.address, reinterpret_cast<const void *>(handle.get()), res);
      }
    } else {
      int32_t gateway_size = discovery->get_ingress_size();
      discovery->reset_ingress_index();
      for (int32_t i = 0; i < gateway_size; ++i) {
        atbus::channel::channel_address_t addr;
        const atapp::protocol::atapp_gateway &gateway = discovery->next_ingress_gateway();
        if (!match_gateway(gateway)) {
          FWLOGDEBUG("atapp endpoint {}({}) skip unmatched gateway {}", ret->get_id(), ret->get_name(),
                     gateway.address());
          continue;
        }
        atbus::channel::make_address(gateway.address(), addr);
        std::transform(addr.scheme.begin(), addr.scheme.end(), addr.scheme.begin(),
                       ::atfw::util::string::tolower<char>);

        connector_protocol_map_t::mapped_type connector_protocol = nullptr;
        {
          std::lock_guard<std::recursive_mutex> lock_guard{connectors_lock_};
          connector_protocol_map_t::const_iterator iter = connector_protocols_.find(addr.scheme);
          if (iter == connector_protocols_.end()) {
            FWLOGDEBUG("atapp endpoint {}({}) skip unsupported address {}", ret->get_id(), ret->get_name(),
                       addr.address);
            continue;
          }

          if (!iter->second) {
            FWLOGDEBUG("atapp endpoint {}({}) skip unsupported address {}", ret->get_id(), ret->get_name(),
                       addr.address);
            continue;
          }
          connector_protocol = iter->second;
        }

        // Skip loopback and use internal loopback connector
        if (is_loopback && !connector_protocol->support_loopback()) {
          continue;
        }

        const int res = connector_protocol->on_start_connect(*discovery, *ret, addr, handle);
        const bool retained = handle.use_count() > 1;
        if (0 == res && retained && !handle->is_closing() && !atapp_endpoint::internal_accessor::is_closing(*ret)) {
          const bool notify_on_drain =
              connector_protocol != atbus_connector_ && connector_protocol != loopback_connector_;
          atapp_connector_bind_helper::bind(*handle, *connector_protocol, notify_on_drain);
          atapp_endpoint_bind_helper::bind(*handle, *ret);

          FWLOGINFO("connect address {} of atapp endpoint {}({}) success and use handle {}", ret->get_id(),
                    ret->get_name(), addr.address, reinterpret_cast<const void *>(handle.get()));
          break;
        }
        FWLOGINFO("skip address {} of atapp endpoint {}({}) with handle {}, connect result {}", ret->get_id(),
                  ret->get_name(), addr.address, reinterpret_cast<const void *>(handle.get()), res);
        if (retained) {
          // 尚未绑定，直接通知失败的连接器释放句柄，避免把旧引用误判为下一次接管。
          handle->close();
          connector_protocol->on_close_connection(*handle);
          if (handle.use_count() != 1) {
            break;
          }
        }
        // on_close_connection 也可能移除端点。
        if (i + 1 == gateway_size || atapp_endpoint::internal_accessor::is_closing(*ret)) {
          break;
        }
        atapp_connector_bind_helper::reset_for_retry(*handle);
      }
    }
  }

  return ret;
}

LIBATAPP_MACRO_API atapp_endpoint *app::get_endpoint(uint64_t by_id) {
  endpoint_index_by_id_t::iterator iter_id = endpoint_index_by_id_.find(by_id);
  if (iter_id != endpoint_index_by_id_.end()) {
    atapp_endpoint::internal_accessor::touch(*iter_id->second);
    return iter_id->second.get();
  }

  return nullptr;
}

LIBATAPP_MACRO_API const atapp_endpoint *app::get_endpoint(uint64_t by_id) const noexcept {
  endpoint_index_by_id_t::const_iterator iter_id = endpoint_index_by_id_.find(by_id);
  if (iter_id != endpoint_index_by_id_.end()) {
    atapp_endpoint::internal_accessor::touch(*iter_id->second);
    return iter_id->second.get();
  }

  return nullptr;
}

LIBATAPP_MACRO_API atapp_endpoint *app::get_endpoint(const std::string &by_name) {
  endpoint_index_by_name_t::iterator iter_name = endpoint_index_by_name_.find(by_name);
  if (iter_name != endpoint_index_by_name_.end()) {
    atapp_endpoint::internal_accessor::touch(*iter_name->second);
    return iter_name->second.get();
  }

  return nullptr;
}

LIBATAPP_MACRO_API const atapp_endpoint *app::get_endpoint(const std::string &by_name) const noexcept {
  endpoint_index_by_name_t::const_iterator iter_name = endpoint_index_by_name_.find(by_name);
  if (iter_name != endpoint_index_by_name_.end()) {
    atapp_endpoint::internal_accessor::touch(*iter_name->second);
    return iter_name->second.get();
  }

  return nullptr;
}

LIBATAPP_MACRO_API bool app::match_gateway(const atapp::protocol::atapp_gateway &checked) const noexcept {
  if (checked.address().empty()) {
    return false;
  }

  if (!checked.match_scope().empty() && !match_gateway_scope(checked)) {
    return false;
  }

  if (checked.match_hosts_size() > 0 && !match_gateway_hosts(checked)) {
    return false;
  }

  if (checked.match_namespaces_size() > 0 && !match_gateway_namespace(checked)) {
    return false;
  }

  if (checked.match_labels_size() > 0 && !match_gateway_labels(checked)) {
    return false;
  }

  return true;
}

LIBATAPP_MACRO_API void app::setup_logger(atfw::util::log::log_wrapper &logger, const std::string &min_level,
                                          const atapp::protocol::atapp_log_category &log_conf) const noexcept {
  atfw::util::log::log_level log_level_id = atfw::util::log::log_formatter::get_level_by_name(min_level);

  // init and set prefix
  if (0 != logger.init(log_level_id)) {
    FWLOGERROR("Log initialize for {}({}) failed, skipped", log_conf.name(), log_conf.index());
    return;
  }

  if (!log_conf.prefix().empty()) {
    logger.set_prefix_format(log_conf.prefix());
  }

  // load stacktrace configure
  if (!log_conf.stacktrace().min().empty() || !log_conf.stacktrace().max().empty()) {
    atfw::util::log::log_level stacktrace_level_min = atfw::util::log::log_level::kDisabled;
    atfw::util::log::log_level stacktrace_level_max = atfw::util::log::log_level::kDisabled;
    if (!log_conf.stacktrace().min().empty()) {
      stacktrace_level_min = atfw::util::log::log_formatter::get_level_by_name(log_conf.stacktrace().min());
    }

    if (!log_conf.stacktrace().max().empty()) {
      stacktrace_level_max = atfw::util::log::log_formatter::get_level_by_name(log_conf.stacktrace().max());
    }

    logger.set_stacktrace_level(stacktrace_level_min, stacktrace_level_max);
  }

  // For now, only log level can be reload
  size_t old_sink_number = logger.sink_size();
  size_t new_sink_number = 0;

  // register log handles
  for (int j = 0; j < log_conf.sink_size(); ++j) {
    const ::atframework::atapp::protocol::atapp_log_sink &log_sink = log_conf.sink(j);
    atfw::util::log::log_level log_handle_min = atfw::util::log::log_level::kDebug;
    atfw::util::log::log_level log_handle_max = atfw::util::log::log_level::kFatal;
    if (!log_sink.level().min().empty()) {
      log_handle_min = atfw::util::log::log_formatter::get_level_by_name(log_sink.level().min());
    }
    if (!log_sink.level().max().empty()) {
      log_handle_max = atfw::util::log::log_formatter::get_level_by_name(log_sink.level().max());
    }

    // register log sink
    if (new_sink_number >= old_sink_number) {
      std::unordered_map<std::string, log_sink_maker::log_reg_t>::const_iterator iter = log_reg_.find(log_sink.type());
      if (iter != log_reg_.end()) {
        atfw::util::log::log_wrapper::log_handler_t log_handler =
            iter->second(logger, j, conf_.log, log_conf, log_sink);
        logger.add_sink(std::move(log_handler), log_handle_min, log_handle_max);
        ++new_sink_number;
      } else {
        FWLOGERROR("Unavailable log type {} for log {}({}), you can add log type register handle before init.",
                   log_sink.type(), log_conf.name(), log_conf.index());
      }
    } else {
      logger.set_sink(new_sink_number, log_handle_min, log_handle_max);
      ++new_sink_number;
    }
  }

  while (logger.sink_size() > new_sink_number) {
    logger.pop_sink();
  }
}

LIBATAPP_MACRO_API int app::add_custom_timer_with_system_clock(std::chrono::system_clock::duration delta,
                                                               jiffies_timer_handle_t &&fn, void *priv_data,
                                                               jiffies_timer_watcher_t *watcher) {
  return custom_timer_controller_->add_timer(get_custom_timer_tick_offset(delta), std::move(fn), priv_data, watcher);
}

LIBATAPP_MACRO_API int app::add_custom_timer_with_system_clock(std::chrono::system_clock::time_point timeout_tp,
                                                               jiffies_timer_handle_t &&fn, void *priv_data,
                                                               jiffies_timer_watcher_t *watcher) {
  // Use duration-based delta computation to avoid dependency on custom_timer_controller_.get_last_tick().
  // When timers are added outside of tick() (e.g. from atbus callbacks during run_noblock()),
  // last_tick_ may not be synced to current time, causing timeout_tick - last_tick_ to exceed
  // get_max_tick_distance() and fail with EN_JTET_TIMEOUT_EXTENDED.
  const auto sys_now = get_tick_or_sys_time();
  if (timeout_tp <= sys_now) {
    return custom_timer_controller_->add_timer(1, std::move(fn), priv_data, watcher);
  }

  return custom_timer_controller_->add_timer(get_custom_timer_tick_offset(timeout_tp - sys_now), std::move(fn),
                                             priv_data, watcher);
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
LIBATAPP_MACRO_API void app::remove_custom_timer(jiffies_timer_watcher_t &watcher) {
  auto timer_handle = watcher.lock();
  if (timer_handle) {
    jiffies_timer_t::remove_timer(*timer_handle);
  }
  watcher.reset();
}

#if !defined(NDEBUG)

LIBATAPP_MACRO_API atfw::util::time::time_utility::raw_time_t app::get_sys_now() noexcept {
  return atfw::util::time::time_utility::sys_now() + atapp_get_sys_now_offset();
}

LIBATAPP_MACRO_API void app::test_set_sys_now(atfw::util::time::time_utility::raw_time_t tp) noexcept {
  atfw::util::time::time_utility::update();
  atapp_get_sys_now_offset() = tp - atfw::util::time::time_utility::sys_now();
}

#endif

void app::ev_stop_timeout(uv_timer_t *handle) {
  assert(handle && handle->data);

  if (nullptr != handle && nullptr != handle->data) {
    app *self = reinterpret_cast<app *>(handle->data);
    self->set_flag(flag_t::kTimeout, true);
  }

  if (nullptr != handle) {
    uv_stop(handle->loop);
  }
}

bool app::set_flag(flag_t f, bool v) {
  const int32_t f_value = static_cast<int32_t>(f);
  if (f_value < 0 || f_value >= static_cast<int32_t>(flag_t::kFlagMax)) {
    return false;
  }

  uint64_t mask_value = static_cast<uint64_t>(1) << static_cast<uint32_t>(f_value);

  uint64_t current_value = flags_.load(std::memory_order_acquire);
  while (true) {
    uint64_t expect_value = v ? (current_value | mask_value) : (current_value & (~mask_value));
    if (current_value == expect_value) {
      return v;
    }

    if (flags_.compare_exchange_weak(current_value, expect_value, std::memory_order_acq_rel)) {
      return !v;
    }
  }

  return 0 != (current_value & mask_value);
}

LIBATAPP_MACRO_API bool app::check_flag(flag_t f) const noexcept {
  const int32_t f_value = static_cast<int32_t>(f);
  if (f_value < 0 || f_value >= static_cast<int32_t>(flag_t::kFlagMax)) {
    return false;
  }

  return 0 != (flags_.load(std::memory_order_acquire) & (static_cast<uint64_t>(1) << static_cast<uint32_t>(f_value)));
}

int app::apply_configure() {
  std::string old_name = conf_.origin.name();
  std::string old_hostname = conf_.origin.hostname();
  std::string old_identity = conf_.origin.identity();

  conf_.previous_origin.Clear();
  conf_.previous_origin.Swap(&conf_.origin);

  parse_configures_into(conf_.origin, "atapp", "ATAPP");

  // id and id mask
  if (conf_.id_mask.empty()) {
    split_ids_by_string(conf_.origin.id_mask().c_str(), conf_.id_mask);
  }

  if (!conf_.id_cmd.empty()) {
    conf_.id = convert_app_id_by_string(conf_.id_cmd.c_str());
  }

  if (0 == conf_.id) {
    conf_.id = convert_app_id_by_string(conf_.origin.id().c_str());
  }

  // Changing name is not allowed
  if (!old_name.empty()) {
    conf_.origin.set_name(old_name);
  } else if (conf_.origin.name().empty()) {
    if (!conf_.origin.metadata().name().empty()) {
      conf_.origin.set_name(conf_.origin.metadata().name());
    } else {
      conf_.origin.set_name(LOG_WRAPPER_FWAPI_FORMAT("{}-0x{:x}", conf_.origin.type_name(), conf_.id));
    }
  }

  {
    XXH128_hash_t hash_out =
        XXH3_128bits_withSeed(reinterpret_cast<const void *>(conf_.origin.name().data()), conf_.origin.name().size(),
                              static_cast<XXH64_hash_t>(LIBATAPP_MACRO_HASH_MAGIC_NUMBER));
    conf_.hash_code = LOG_WRAPPER_FWAPI_FORMAT("{:016X}{:016X}", hash_out.high64, hash_out.low64);
  }

  // Changing hostname is not allowed
  if (!old_hostname.empty()) {
    conf_.origin.set_hostname(old_hostname);
  } else if (conf_.origin.hostname().empty()) {
    if (!conf_.origin.metadata().name().empty()) {
      conf_.origin.set_hostname(conf_.origin.metadata().name());
    } else if (!conf_.origin.runtime().status().pod_ip().empty()) {
      conf_.origin.set_hostname(conf_.origin.runtime().status().pod_ip());
    } else if (!conf_.origin.runtime().status().pod_ips().empty()) {
      const auto &pod_ips = conf_.origin.runtime().status().pod_ips();
      size_t begin_pos = 0;
      size_t end_pos = 1;
      while (end_pos < pod_ips.size()) {
        if (pod_ips[end_pos] == ',') {
          auto trimed_str = atfw::util::string::trim(pod_ips.data() + begin_pos, end_pos - begin_pos);
          if (trimed_str.second > 0) {
            conf_.origin.set_hostname(trimed_str.first, trimed_str.second);
            break;
          }

          begin_pos = end_pos + 1;
        }
        ++end_pos;
      }

      if (conf_.origin.hostname().empty() && begin_pos < pod_ips.size() && end_pos <= pod_ips.size() &&
          end_pos > begin_pos) {
        auto trimed_str = atfw::util::string::trim(pod_ips.data() + begin_pos, end_pos - begin_pos);
        if (trimed_str.second > 0) {
          conf_.origin.set_hostname(trimed_str.first, trimed_str.second);
        }
      }
    }
  }

  if (!conf_.origin.hostname().empty()) {
    atbus::node::set_hostname(conf_.origin.hostname());
  }

  // Changing identity is not allowed
  if (!old_identity.empty()) {
    conf_.origin.set_identity(old_identity);
  }
  if (conf_.origin.identity().empty()) {
    std::stringstream identity_stream;
    identity_stream << atfw::util::file_system::get_abs_path(conf_.execute_path) << '\n';
    identity_stream << atfw::util::file_system::get_abs_path(conf_.conf_file.c_str()) << '\n';
    identity_stream << "id: " << conf_.id << '\n';
    identity_stream << "name: " << conf_.origin.name() << '\n';
    identity_stream << "hostname: " << conf_.origin.hostname() << '\n';
    std::string identity_buffer = identity_stream.str();
    conf_.origin.set_identity(atfw::util::hash::sha::hash_to_hex(atfw::util::hash::sha::EN_ALGORITHM_SHA256,
                                                                 identity_buffer.c_str(), identity_buffer.size()));
  }

  // reset metadata from configure
  if (conf_.origin.has_metadata()) {
    conf_.metadata = conf_.origin.metadata();
    conf_.runtime_pod_stateful_index = static_cast<int32_t>(atapp_pod_stateful_index::kUnset);
  }

  if (conf_.origin.has_runtime()) {
    mutable_runtime_configure() = conf_.origin.runtime();
  }

  // timer configure
  {
    const auto old_interval = endpoint_check_.interval;
    protobuf_to_chrono_set_duration(endpoint_check_.interval, conf_.origin.timer().endpoint_leak_check_interval());
    if (endpoint_check_.interval <= std::chrono::steady_clock::duration::zero()) {
      endpoint_check_.interval = endpoint_check_t::default_interval();
    }
    // 异常巡检至少间隔两个正常回收周期，避免把等待 GC、握手或冷却的句柄当作泄露。
    using duration = std::chrono::steady_clock::duration;
    auto timeout = [](const google::protobuf::Duration &value, std::chrono::seconds fallback) {
      duration result{};
      protobuf_to_chrono_set_duration(result, value);
      return result > duration::zero() ? result : duration{fallback};
    };
    const auto &bus = conf_.origin.bus();
    const auto &gc = conf_.origin.timer().endpoint_gc_timeout();
    const auto longest = (std::max)({
        std::chrono::duration_cast<duration>(get_configure_idle_proxy_timeout()),
        std::chrono::duration_cast<duration>(get_configure_message_timeout()),
        timeout(gc, std::chrono::seconds(gc.seconds() < 0 ? 60 : 0)),
        timeout(bus.first_idle_timeout(), std::chrono::seconds(0)),
        timeout(bus.lost_topology_timeout(), std::chrono::seconds(120)),
        timeout(bus.reconnect_max_interval(), std::chrono::seconds(60)),
    });
    endpoint_check_.interval = (std::max)(endpoint_check_.interval, longest * 2);
    // 重载时保留已等待的时间，正在分帧巡检时只调整下一轮间隔。
    if (endpoint_check_.phase == endpoint_check_t::kById && endpoint_check_.bucket_count == 0) {
      endpoint_check_.next += endpoint_check_.interval - old_interval;
    }

    conf_.timer_tick_interval = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds(conf_.origin.timer().tick_interval().seconds()));
    conf_.timer_tick_interval += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::nanoseconds(conf_.origin.timer().tick_interval().nanos()));

    if (conf_.timer_tick_interval < std::chrono::milliseconds(1)) {
      conf_.timer_tick_interval =
          std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds(8));
    }

    conf_.timer_tick_round_timeout = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds(conf_.origin.timer().tick_round_timeout().seconds()));
    conf_.timer_tick_round_timeout += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::nanoseconds(conf_.origin.timer().tick_round_timeout().nanos()));

    if (conf_.timer_tick_round_timeout < conf_.timer_tick_interval) {
      conf_.timer_tick_round_timeout = conf_.timer_tick_interval * 8;
    }

    conf_.timer_reserve_permille = conf_.origin.timer().reserve_permille();
    if (conf_.timer_reserve_permille <= 0) {
      conf_.timer_reserve_permille = 10;
    } else if (conf_.timer_reserve_permille >= 1000) {
      conf_.timer_reserve_permille = 999;
    }

    conf_.timer_reserve_interval_min = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds(conf_.origin.timer().reserve_interval_min().seconds()));
    conf_.timer_reserve_interval_min += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::nanoseconds(conf_.origin.timer().reserve_interval_min().nanos()));
    if (conf_.timer_reserve_interval_min < std::chrono::microseconds(1)) {
      conf_.timer_reserve_interval_min =
          std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::microseconds(100));
    }

    conf_.timer_reserve_interval_max = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds(conf_.origin.timer().reserve_interval_max().seconds()));
    conf_.timer_reserve_interval_max += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::nanoseconds(conf_.origin.timer().reserve_interval_max().nanos()));
    if (conf_.timer_reserve_interval_max < std::chrono::milliseconds(1)) {
      conf_.timer_reserve_interval_max =
          std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds(1));
    }
    if (conf_.timer_reserve_interval_max < conf_.timer_reserve_interval_min) {
      conf_.timer_reserve_interval_max = conf_.timer_reserve_interval_min;
    }

    conf_.timer_reserve_interval_tick = std::chrono::system_clock::duration{
        conf_.timer_tick_interval.count() * (1000 - conf_.timer_reserve_permille) / 1000};
    {
      std::chrono::system_clock::duration reserve_interval_tick_from_min =
          std::chrono::system_clock::duration{conf_.timer_reserve_interval_min.count() *
                                              (1000 - conf_.timer_reserve_permille) / conf_.timer_reserve_permille};
      if (reserve_interval_tick_from_min > conf_.timer_reserve_interval_tick) {
        conf_.timer_reserve_interval_tick = reserve_interval_tick_from_min;
      }
    }
  }

  // inherited_labels 只用于过滤节点/gateway 标签, 与配置顺序无关。统一排序并缓存指纹:
  // 排序使顺序调整不会改变指纹, 缓存使发送路径上的同版本跳过判断无需重复计算
  if (conf_.origin.has_bus() && conf_.origin.bus().inherited_labels_size() > 1) {
    auto *inherited_labels = conf_.origin.mutable_bus()->mutable_inherited_labels();
    std::sort(inherited_labels->begin(), inherited_labels->end());
  }
  bus_inherited_labels_hash_ = hash_inherited_labels(conf_.origin.bus().inherited_labels());

  // atbus configure
  apply_atbus_configure(conf_.bus_conf, conf_.origin.bus(), conf_.metadata);

  // windows minidump configure
  setup_windows_minidump(conf_.origin.debug(), conf_.origin.name());

  return 0;
}  // namespace atapp

void app::run_ev_loop(int run_mode) {
  atfw::util::time::time_utility::update();
  process_custom_timers();

  ev_loop_t *loop = get_evloop();
  if (bus_node_) {
    assert(loop);
    // step X. loop uv_run util stop flag is set
    if (nullptr != loop) {
      flag_guard_t in_callback_guard(*this, flag_t::kInCallback);
      uv_run(loop, static_cast<uv_run_mode>(run_mode));
    }

    if (0 != pending_signals_[0]) {
      process_signals();
    }

    if (check_flag(flag_t::kStoping)) {
      set_flag(flag_t::kStopped, true);

      if (check_flag(flag_t::kTimeout)) {
        // step X. notify all modules timeout
        for (module_ptr_t &mod : modules_) {
          if (mod->is_enabled()) {
            FWLOGERROR("try to stop module {} but timeout", mod->name());
            mod->timeout();
            mod->disable();
          }
        }
      } else {
        // step X. notify all modules to finish and wait for all modules stop
        for (module_ptr_t &mod : modules_) {
          if (!mod->is_enabled()) {
            continue;
          }

          if (mod->check_suspend_stop()) {
            // any module stop running will make app wait
            set_flag(flag_t::kStopped, false);
            continue;
          }

          int res = mod->stop();
          if (0 == res) {
            mod->disable();
          } else if (res < 0) {
            mod->disable();
            FWLOGERROR("try to stop module {} but failed and return {}", mod->name(), res);
          } else {
            // any module stop running will make app wait
            set_flag(flag_t::kStopped, false);
          }
        }

        // step X. if stop is blocked and timeout not triggered, setup stop timeout and waiting for all modules finished
        if (!tick_timer_.timeout_timer && nullptr != loop) {
          setup_timeout_timer(conf_.origin.timer().stop_timeout());
        }
      }

#ifdef ATBUS_MACRO_AUDP_V1
      // A stop command's reliable response may still be waiting for its ACK.
      if (check_flag(flag_t::kStopped) && !check_flag(flag_t::kTimeout) && tick_timer_.timeout_timer != nullptr &&
          bus_node_ != nullptr && bus_node_->has_pending_audp_send()) {
        set_flag(flag_t::kStopped, false);
      }
#endif
      // stop atbus after all module closed
      if (check_flag(flag_t::kStopped) && bus_node_ && ::atbus::node::state_t::kCreated != bus_node_->get_state() &&
          !bus_node_->check_flag(::atbus::node::flag_t::kShutdown)) {
        bus_node_->shutdown(EN_ATBUS_ERR_SUCCESS);
      }
    }

    // if atbus is at shutdown state, loop event dispatcher using next while iterator
  }
}

int app::run_inner(int run_mode) {
  if (!check_flag(flag_t::kInitialized) && !check_flag(flag_t::kInitializing)) {
    return EN_ATAPP_ERR_NOT_INITED;
  }

  ev_loop_t *loop = get_evloop();
  if (nullptr == loop) {
    return EN_ATAPP_ERR_NOT_INITED;
  }

  stats_.last_proc_event_count = 0;
  if (check_flag(flag_t::kInCallback)) {
    return 0;
  }

  if (mode_t::kStart != mode_) {
    return 0;
  }

  run_ev_loop(run_mode);

  if (is_closed() && is_inited()) {
    // close timer
    close_timer(tick_timer_.tick_timer);
    close_timer(tick_timer_.timeout_timer);

    // cleanup modules
    for (std::vector<module_ptr_t>::reverse_iterator rit = modules_.rbegin(); rit != modules_.rend(); ++rit) {
      if (*rit) {
        (*rit)->cleanup();
      }
    }

    if (evt_on_all_module_cleaned_) {
      evt_on_all_module_cleaned_(*this);
    }

    // The app tick timer has stopped. Complete the node shutdown here so its
    // listeners and pending close callbacks do not wait for app destruction.
    if (bus_node_ && ::atbus::node::state_t::kCreated != bus_node_->get_state()) {
      flag_guard_t in_callback_guard(*this, flag_t::kInCallback);
      bus_node_->reset();
    }

    // cleanup pid file
    cleanup_pidfile();

    set_flag(flag_t::kInitialized, false);
    set_flag(flag_t::kRunning, false);

    // finally events
    app_evt_on_finally();
  }

  if (stats_.last_proc_event_count > 0) {
    return 1;
  }

  return 0;
}

void app::_app_setup_signal_handle(int signo) {
  // Signal handle has a limited stack can process signal on next proc to keep signal safety
  app *current = app::last_instance_;
  if (nullptr == current || current->is_fork_child()) {
    return;
  }

  for (int i = 0; i < static_cast<int>(internal_options_t::kMaxSignalCount); ++i) {
    if (0 == current->pending_signals_[i]) {
      current->pending_signals_[i] = signo;
      break;
    }
  }

  ev_loop_t *loop = current->get_evloop();
  if (nullptr != loop) {
    uv_stop(loop);
  }
}

void app::process_signals() {
  if (0 == pending_signals_[0]) {
    return;
  }

  int signals[static_cast<size_t>(internal_options_t::kMaxSignalCount)] = {0};
  memcpy(signals, pending_signals_, sizeof(pending_signals_));
  memset(pending_signals_, 0, sizeof(pending_signals_));

  for (int i = 0; i < static_cast<int>(internal_options_t::kMaxSignalCount); ++i) {
    if (0 == signals[i]) {
      break;
    }

    process_signal(signals[i]);
  }
}

void app::process_signal(int signo) {
  switch (signo) {
#ifndef WIN32
    case SIGSTOP:
#endif
    case SIGTERM: {
      conf_.upgrade_mode = false;
      stop();
      break;
    }

    default: {
      break;
    }
  }
}

void app::check_endpoint_leaks() {
  auto &scan = endpoint_check_;
  const auto now = std::chrono::steady_clock::now();
  if (now < scan.next) {
    return;
  }

  // 每个外层 tick 只做一批。清理可能同步触发用户回调，调用前记下下一项的键。
  const auto configured_batch_size = conf_.origin.timer().endpoint_leak_check_batch_size();
  const size_t batch_size = configured_batch_size > 0 ? configured_batch_size : 30;
  std::chrono::steady_clock::duration batch_timeout;
  protobuf_to_chrono_set_duration(batch_timeout, conf_.origin.timer().endpoint_leak_check_batch_timeout());
  if (batch_timeout <= std::chrono::steady_clock::duration::zero()) {
    batch_timeout = std::chrono::milliseconds(16);
  }

  size_t remaining = batch_size;
  auto can_continue = [&]() {
    return remaining > 0 && !is_closing() &&
           (remaining == batch_size || std::chrono::steady_clock::now() - now < batch_timeout);
  };

  auto scan_index = [&](const auto &index, auto &cursor, auto check, auto release) {
    // 扩容或游标被删除时从头扫描，同一轮的标记不会触发释放。
    auto resume = [&]() {
      auto iter = scan.bucket_count == index.bucket_count() ? index.find(cursor) : index.begin();
      scan.bucket_count = index.bucket_count();
      return iter == index.end() ? index.begin() : iter;
    };
    auto iter = resume();
    while (iter != index.end()) {
      if (!can_continue()) {
        cursor = iter->first;
        return false;
      }
      --remaining;
      if (!check(iter->second)) {
        ++iter;
        continue;
      }
      // 释放端点或句柄可能修改索引，先保存下一项的键。
      auto next = std::next(iter);
      const bool last = next == index.end();
      if (!last) {
        cursor = next->first;
      }
      release(iter->second);
      if (last) {
        break;
      }
      iter = resume();
    }
    scan.bucket_count = 0;
    return true;
  };

  auto check_endpoint = [&](const atapp_endpoint::ptr_t &ep) {
    if (!ep) {
      return false;
    }
    const bool has_downstream = atapp_endpoint::internal_accessor::is_replaced(*ep) && atbus_connector_ &&
                                atbus_connector_->has_downstream(*ep);
    return atapp_endpoint::internal_accessor::check_leak(*ep, scan.odd, has_downstream);
  };

  if (scan.phase == endpoint_check_t::kById) {
    if (!scan_index(endpoint_index_by_id_, scan.id, check_endpoint,
                    atapp_endpoint::internal_accessor::release_leaked)) {
      return;
    }
    scan.id = 0;
    scan.phase = endpoint_check_t::kByName;
  }

  if (scan.phase == endpoint_check_t::kByName) {
    if (!scan_index(endpoint_index_by_name_, scan.name, check_endpoint,
                    atapp_endpoint::internal_accessor::release_leaked)) {
      return;
    }
    scan.name.clear();
    scan.phase = endpoint_check_t::kHandles;
  }

  if (scan.phase == endpoint_check_t::kHandles) {
    auto check = [&](const auto &handle) { return atbus_connector_->check_handle_leak(handle, scan.odd); };
    auto release = [&](const auto &handle) { atbus_connector_->release_leaked_handle(handle); };
    if (atbus_connector_ && !scan_index(atbus_connector_->handles_, scan.id, check, release)) {
      return;
    }
    scan.id = 0;
    scan.phase = endpoint_check_t::kWakers;
  }

  for (auto iter = endpoint_waker_.upper_bound(scan.waker); iter != endpoint_waker_.end();) {
    if (!can_continue()) {
      return;
    }
    --remaining;
    scan.waker = iter->first;
    auto &record = iter->second;
    auto ep = record.endpoint.lock();
    const bool orphan = !ep || atapp_endpoint::internal_accessor::is_closing(*ep);
    if (orphan && record.suspect) {
      endpoint_waker_.erase(iter);
      FWLOGWARNING("atapp {:#x} release orphan endpoint waker {} at {:%F %T}", get_app_id(),
                   reinterpret_cast<const void *>(scan.waker.second), scan.waker.first);
      // 从已处理的键之后继续，跳过期间被取消的唤醒。
      iter = endpoint_waker_.upper_bound(scan.waker);
    } else {
      record.suspect = orphan;
      ++iter;
    }
  }

  scan.waker = {std::chrono::system_clock::from_time_t(0), nullptr};
  scan.phase = endpoint_check_t::kById;
  scan.odd = !scan.odd;
  // 从本轮结束计时，避免分帧或长时间停顿后连续判定。
  scan.next = std::chrono::steady_clock::now() + scan.interval;
}

int32_t app::process_internal_events(const atfw::util::time::time_utility::raw_time_t &end_tick) {
  int32_t ret = 0;
  unsigned wake_count = 0;
  bool more_messages = true;
  bool first_round = true;
  while ((first_round || get_sys_now() < end_tick) && more_messages) {
    first_round = false;
    int32_t round_res = 0;
    if (!endpoint_waker_.empty() && endpoint_waker_.begin()->first.first <= tick_timer_.last_tick_timepoint) {
      atapp_endpoint::ptr_t ep = endpoint_waker_.begin()->second.endpoint.lock();
      if (ep) {
        atapp_endpoint::internal_accessor::consume_waker(*ep, endpoint_waker_.begin()->first.first);
      }
      endpoint_waker_.erase(endpoint_waker_.begin());
      ++stats_.endpoint_wake_count;

      if (ep) {
        FWLOGDEBUG("atapp {:#x}({}) wakeup endpint {}({:#x}, {})", get_app_id(), get_app_name(),
                   reinterpret_cast<const void *>(ep.get()), ep->get_id(), ep->get_name());
        int32_t res = ep->retry_pending_messages(tick_timer_.last_tick_timepoint, conf_.origin.bus().loop_times());
        if (res > 0) {
          round_res += res;
        }

        // Delay recycle
        if ((!ep->has_connection_handle() || atapp_endpoint::internal_accessor::is_replaced(*ep)) &&
            0 == ep->get_pending_message_count() && !atapp_endpoint::internal_accessor::is_closing(*ep)) {
          if (tick_timer_.last_tick_timepoint < ep->get_gc_timepoint()) {
            ep->add_waker(ep->get_gc_timepoint());
          } else if (atbus_connector_ && atbus_connector_->has_downstream(*ep)) {
            // 同名替换不应中断其他端点仍在使用的代理链。
            atapp_endpoint::internal_accessor::defer_replaced_endpoint(*ep);
          } else {
            if (atapp_endpoint::internal_accessor::is_replaced(*ep)) {
              FWLOGINFO("atapp {:#x} release idle endpoint {:#x}({}) after name replacement", get_app_id(),
                        ep->get_id(), ep->get_name());
            }
            remove_endpoint(ep);
          }
        }
      }
      // get_sys_now() 使用缓存时间。分批采样，让大量到期回调也受本轮预算限制。
      if (++wake_count == 16) {
        atfw::util::time::time_utility::update();
        wake_count = 0;
      }
    }

    if (loopback_connector_) {
      round_res += loopback_connector_->process(end_tick, conf_.origin.bus().loop_times());
    }

    if (round_res > 0) {
      ret += round_res;
    } else {
      // 已释放的端点或仅更新 GC 时间的唤醒不产生消息，仍要处理其他到期队列。
      more_messages =
          !endpoint_waker_.empty() && endpoint_waker_.begin()->first.first <= tick_timer_.last_tick_timepoint;
    }
  }

  return ret;
}

int32_t app::process_custom_timers() {
  const auto sys_now = get_tick_or_sys_time();
  int res = custom_timer_controller_->tick(get_custom_timer_tick(sys_now));
  if (res == jiffies_timer_t::error_type_t::EN_JTET_NOT_INITED) {
    custom_timer_controller_->init(get_custom_timer_tick(sys_now));
    res = custom_timer_controller_->tick(get_custom_timer_tick(sys_now));
  }

  if (res < 0) {
    res = 0;
  }
  return res;
}

atapp_endpoint::ptr_t app::auto_mutable_self_endpoint() {
  auto self_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  if (!self_discovery) {
    return nullptr;
  }

  atapp::protocol::atapp_discovery self_discovery_info;
  pack(self_discovery_info);
  self_discovery->copy_from(self_discovery_info, atapp::etcd_discovery_node::node_version(), 0);

  return mutable_endpoint(self_discovery);
}

namespace {
static bool setup_load_sink_from_environment(gsl::string_view /*prefix*/, atapp::protocol::atapp_log_sink & /*out*/,
                                             configure_key_set * /*dump_existed_set*/,
                                             gsl::string_view /*exist_set_prefix*/) {
  // We do not load custom log configure from environment right now
  return false;
}

static void setup_load_category_from_environment(
    gsl::string_view prefix,
    ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::RepeatedPtrField<atapp::protocol::atapp_log_category> &out,
    configure_key_set *dump_existed_set, gsl::string_view exist_set_prefix) {
  for (int32_t cat_default_index = 0;; ++cat_default_index) {
    std::string cat_prefix = atfw::util::log::format("{}_CATEGORY_{}", prefix, cat_default_index);
    std::transform(cat_prefix.begin(), cat_prefix.end(), cat_prefix.begin(), atfw::util::string::toupper<char>);

    std::string cat_name_key = atfw::util::log::format("{}_NAME", cat_prefix);
    std::string log_name = atfw::util::file_system::getenv(cat_name_key.c_str());
    if (log_name.empty()) {
      break;
    }

    std::string cat_index_key = atfw::util::log::format("{}_INDEX", cat_prefix);
    std::string cat_index_val = atfw::util::file_system::getenv(cat_index_key.c_str());
    int32_t cat_index = 0;
    if (cat_index_val.empty()) {
      cat_index = cat_default_index;
    } else {
      cat_index = atfw::util::string::to_int<int32_t>(cat_index_val.c_str());
    }

    atapp::protocol::atapp_log_category *log_cat = nullptr;
    for (int i = 0; i < out.size(); ++i) {
      if (out.Get(i).name() == log_name || out.Get(i).index() == cat_index) {
        log_cat = out.Mutable(i);
        cat_index = i;
      }
    }

    if (nullptr == log_cat) {
      log_cat = out.Add();
    }

    if (nullptr == log_cat) {
      FWLOGERROR("log {} malloc category failed, skipped.", log_name);
      return;
    }

    std::string exist_set_category_prefix = atfw::util::log::format("{}category.{}.", exist_set_prefix, cat_index);
    if (nullptr != dump_existed_set) {
      dump_existed_set->insert(
          static_cast<std::string>(exist_set_category_prefix.substr(0, exist_set_category_prefix.size() - 1)));
    }

    environment_loader_dump_to(cat_prefix, *log_cat, dump_existed_set, exist_set_category_prefix);
    // overwrite index
    log_cat->set_index(cat_index);
    if (nullptr != dump_existed_set) {
      dump_existed_set->insert(atfw::util::log::format("{}index", exist_set_category_prefix));
    }

    // register log handles
    for (int32_t log_handle_index = 0;; ++log_handle_index) {
      std::string cat_handle_prefix = atfw::util::log::format("{}_{}_{}", prefix, log_name, log_handle_index);
      std::transform(cat_handle_prefix.begin(), cat_handle_prefix.end(), cat_handle_prefix.begin(),
                     atfw::util::string::toupper<char>);

      std::string cat_handle_type_key = atfw::util::log::format("{}_TYPE", cat_handle_prefix, log_handle_index);
      std::string sink_type = atfw::util::file_system::getenv(cat_handle_type_key.c_str());
      if (sink_type.empty()) {
        break;
      }

      ::atframework::atapp::protocol::atapp_log_sink *log_sink = log_cat->add_sink();
      if (nullptr == log_sink) {
        FWLOGERROR("log {} malloc sink {} (index: {}) failed, skipped.", log_name, sink_type, log_handle_index);
        continue;
      }

      std::string exist_set_sink_prefix =
          atfw::util::log::format("{}sink.{}.", exist_set_category_prefix, log_handle_index);
      if (nullptr != dump_existed_set) {
        dump_existed_set->insert(
            static_cast<std::string>(exist_set_sink_prefix.substr(0, exist_set_sink_prefix.size() - 1)));
      }

      environment_loader_dump_to(cat_handle_prefix, *log_sink, dump_existed_set, exist_set_sink_prefix);
      setup_load_sink_from_environment(cat_handle_prefix, *log_sink, dump_existed_set, exist_set_sink_prefix);
    }
  }
}
}  // namespace

void app::parse_environment_log_categories_into(atapp::protocol::atapp_log &dst,
                                                gsl::string_view load_environemnt_prefix,
                                                configure_key_set *dump_existed_set) noexcept {
  std::string env_level_name;
  env_level_name.reserve(load_environemnt_prefix.size() + 6);
  env_level_name = static_cast<std::string>(load_environemnt_prefix);
  env_level_name += "_LEVEL";

  std::string level_value = atfw::util::file_system::getenv(env_level_name.c_str());
  if (!level_value.empty()) {
    dst.set_level(level_value);

    if (nullptr != dump_existed_set) {
      dump_existed_set->insert("level");
    }
  }

  setup_load_category_from_environment(load_environemnt_prefix, *dst.mutable_category(), dump_existed_set, "");
}

namespace {
static void setup_load_sink(const atfw::util::config::ini_value &log_sink_cfg_src, atapp::protocol::atapp_log_sink &out,
                            configure_key_set *dump_existed_set, gsl::string_view exist_set_prefix) {
  if (out.backend_case() == atapp::protocol::atapp_log_sink::BACKEND_NOT_SET) {
    // Dump all configures into unresolved_key_values
    ini_loader_dump_to(log_sink_cfg_src, *out.mutable_unresolved_key_values(), "", dump_existed_set, exist_set_prefix);
  }
}

static void setup_load_category(
    const atfw::util::config::ini_value &src,
    ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::RepeatedPtrField<atapp::protocol::atapp_log_category> &out,
    configure_key_set *dump_existed_set, gsl::string_view exist_set_prefix) {
  auto cat_array_node = src.get_children().find("category");
  // Compatibile with old ini configure files
  if (src.get_children().end() == cat_array_node) {
    cat_array_node = src.get_children().find("cat");
  }
  if (src.get_children().end() == cat_array_node) {
    return;
  }
  if (!cat_array_node->second) {
    return;
  }

  for (int32_t cat_default_index = 0;; ++cat_default_index) {
    auto cat_node = cat_array_node->second->get_children().find(atfw::util::log::format("{}", cat_default_index));
    if (cat_node == cat_array_node->second->get_children().end()) {
      break;
    }
    if (!cat_node->second) {
      break;
    }
    if (cat_node->second->empty()) {
      break;
    }

    std::string log_name = (*cat_node->second)["name"].as_cpp_string();
    if (log_name.empty()) {
      continue;
    }

    int32_t cat_index = cat_default_index;
    {
      auto cat_index_node = cat_node->second->get_children().find("index");
      if (cat_node->second->get_children().end() != cat_index_node) {
        cat_index = cat_index_node->second->as_int32();
      }
    }

    atapp::protocol::atapp_log_category *log_cat = nullptr;
    for (int i = 0; i < out.size(); ++i) {
      if (out.Get(i).name() == log_name || out.Get(i).index() == cat_index) {
        log_cat = out.Mutable(i);
        cat_index = i;
      }
    }

    if (nullptr == log_cat) {
      log_cat = out.Add();
    }

    if (nullptr == log_cat) {
      FWLOGERROR("log {} malloc category failed, skipped.", log_name);
      return;
    }

    std::string exist_set_category_prefix = atfw::util::log::format("{}category.{}.", exist_set_prefix, cat_index);
    if (nullptr != dump_existed_set) {
      dump_existed_set->insert(
          static_cast<std::string>(exist_set_category_prefix.substr(0, exist_set_category_prefix.size() - 1)));
    }

    ini_loader_dump_to(*cat_node->second, *log_cat, dump_existed_set, exist_set_category_prefix);
    // overwrite index
    log_cat->set_index(cat_index);
    if (nullptr != dump_existed_set) {
      dump_existed_set->insert(atfw::util::log::format("{}index", exist_set_category_prefix));
    }

    auto cat_handles_node = src.get_children().find(log_name);
    if (cat_handles_node == src.get_children().end()) {
      // No handles
      continue;
    }
    if (!cat_handles_node->second) {
      continue;
    }

    // register log handles
    for (int32_t log_handle_index = 0;; ++log_handle_index) {
      auto cat_handle_node =
          cat_handles_node->second->get_children().find(atfw::util::log::format("{}", log_handle_index));
      if (cat_handle_node == cat_handles_node->second->get_children().end()) {
        break;
      }
      if (!cat_handle_node->second) {
        break;
      }

      std::string sink_type = (*cat_handle_node->second)["type"].as_cpp_string();
      if (sink_type.empty()) {
        break;
      }

      ::atframework::atapp::protocol::atapp_log_sink *log_sink = log_cat->add_sink();
      if (nullptr == log_sink) {
        FWLOGERROR("log {} malloc sink {} (index: {}) failed, skipped.", log_name, sink_type, log_handle_index);
        continue;
      }

      std::string exist_set_sink_prefix =
          atfw::util::log::format("{}sink.{}.", exist_set_category_prefix, log_handle_index);
      if (nullptr != dump_existed_set) {
        dump_existed_set->insert(
            static_cast<std::string>(exist_set_sink_prefix.substr(0, exist_set_sink_prefix.size() - 1)));
      }

      ini_loader_dump_to(*cat_handle_node->second, *log_sink, dump_existed_set, exist_set_sink_prefix);
      setup_load_sink(*cat_handle_node->second, *log_sink, dump_existed_set, exist_set_sink_prefix);
    }
  }
}
}  // namespace

void app::parse_ini_log_categories_into(atapp::protocol::atapp_log &dst, const std::vector<gsl::string_view> &path,
                                        configure_key_set *dump_existed_set) const noexcept {
  const atfw::util::config::ini_value *log_root_node = nullptr;
  for (const auto &key : path) {
    if (nullptr == log_root_node) {
      auto iter = cfg_loader_.get_root_node().get_children().find(static_cast<std::string>(key));
      if (iter == cfg_loader_.get_root_node().get_children().end()) {
        break;
      }
      log_root_node = iter->second.get();
    } else {
      auto iter = log_root_node->get_children().find(static_cast<std::string>(key));
      if (iter == log_root_node->get_children().end()) {
        break;
      }
      log_root_node = iter->second.get();
    }
    if (nullptr == log_root_node) {
      break;
    }
  }

  if (nullptr == log_root_node) {
    return;
  }

  {
    auto level_node = log_root_node->get_children().find("level");
    if (level_node != log_root_node->get_children().end() && level_node->second) {
      dst.set_level(level_node->second->as_cpp_string());

      if (nullptr != dump_existed_set) {
        dump_existed_set->insert("level");
      }
    }
  }

  setup_load_category(*log_root_node, *dst.mutable_category(), dump_existed_set, "");
}

namespace {

static void setup_load_sink(const YAML::Node &log_sink_yaml_src, atapp::protocol::atapp_log_sink &out,
                            configure_key_set *dump_existed_set, gsl::string_view exist_set_prefix) {
  if (out.backend_case() == atapp::protocol::atapp_log_sink::BACKEND_NOT_SET) {
    // Dump all configures into unresolved_key_values
    yaml_loader_dump_to(log_sink_yaml_src, *out.mutable_unresolved_key_values(), "", dump_existed_set,
                        exist_set_prefix);
  }
}

static void setup_load_category(
    const YAML::Node &src,
    ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::RepeatedPtrField<atapp::protocol::atapp_log_category> &out,
    configure_key_set *dump_existed_set, gsl::string_view exist_set_prefix) {
  if (!src || !src.IsMap()) {
    return;
  }

  int32_t index = -1;
  int32_t next_index = 0;
  const YAML::Node name_node = src["name"];
  if (!name_node || !name_node.IsScalar()) {
    return;
  }
  const YAML::Node index_node = src["index"];
  if (index_node && index_node.IsScalar()) {
    if (!index_node.Scalar().empty()) {
      atfw::util::string::str2int(index, index_node.Scalar());
    }
  }

  if (name_node.Scalar().empty()) {
    return;
  }

  atapp::protocol::atapp_log_category *log_cat = nullptr;
  for (int i = 0; i < out.size() && nullptr == log_cat; ++i) {
    if (out.Get(i).name() == name_node.Scalar() || index == out.Get(i).index()) {
      log_cat = out.Mutable(i);
    }

    if (out.Get(i).index() >= next_index) {
      next_index = out.Get(i).index() + 1;
    }
  }

  if (nullptr == log_cat) {
    log_cat = out.Add();
    if (nullptr != log_cat) {
      if (index < 0) {
        index = next_index;
      }
      log_cat->set_index(index);
      log_cat->set_name(name_node.Scalar());
    }
  }

  if (nullptr == log_cat) {
    FWLOGERROR("log {} malloc category failed, skipped.", name_node.Scalar());
    return;
  }

  index = log_cat->index();
  std::string exist_set_category_prefix = atfw::util::log::format("{}category.{}.", exist_set_prefix, index);
  if (nullptr != dump_existed_set) {
    dump_existed_set->insert(
        static_cast<std::string>(exist_set_category_prefix.substr(0, exist_set_category_prefix.size() - 1)));
  }

  int old_sink_count = log_cat->sink_size();
  yaml_loader_dump_to(src, *log_cat, dump_existed_set, exist_set_category_prefix);

  // Restore index
  log_cat->set_index(index);

  if (nullptr != dump_existed_set) {
    dump_existed_set->insert(atfw::util::log::format("{}index", exist_set_category_prefix));
  }

  const YAML::Node sink_node = src["sink"];
  if (!sink_node) {
    return;
  }

  if (sink_node.IsMap() && log_cat->sink_size() > old_sink_count) {
    std::string exist_set_sink_prefix = atfw::util::log::format("{}sink.", exist_set_category_prefix);
    if (nullptr != dump_existed_set) {
      dump_existed_set->insert(
          static_cast<std::string>(exist_set_sink_prefix.substr(0, exist_set_sink_prefix.size() - 1)));
    }
    setup_load_sink(sink_node, *log_cat->mutable_sink(old_sink_count), dump_existed_set, exist_set_sink_prefix);
  } else if (sink_node.IsSequence()) {
    for (int i = 0; i + old_sink_count < log_cat->sink_size(); ++i) {
      if (static_cast<size_t>(i) >= sink_node.size()) {
        break;
      }

      std::string exist_set_sink_prefix = atfw::util::log::format("{}sink.{}.", exist_set_category_prefix, i);
      if (nullptr != dump_existed_set) {
        dump_existed_set->insert(
            static_cast<std::string>(exist_set_sink_prefix.substr(0, exist_set_sink_prefix.size() - 1)));
      }

      setup_load_sink(sink_node[i], *log_cat->mutable_sink(i + old_sink_count), dump_existed_set,
                      exist_set_sink_prefix);
    }
  }
}
}  // namespace

void app::parse_yaml_log_categories_into(atapp::protocol::atapp_log &dst, const std::vector<gsl::string_view> &path,
                                         configure_key_set *dump_existed_set) const noexcept {
  for (yaml_conf_map_t::const_iterator iter = yaml_loader_.begin(); iter != yaml_loader_.end(); ++iter) {
    for (size_t i = 0; i < iter->second.size(); ++i) {
#if defined(LIBATFRAME_UTILS_ENABLE_EXCEPTION) && LIBATFRAME_UTILS_ENABLE_EXCEPTION
      try {
#endif
        const YAML::Node log_node = yaml_loader_get_child_by_path(iter->second[i], path);
        if (!log_node || !log_node.IsMap()) {
          continue;
        }
        const YAML::Node log_level_node = log_node["level"];
        if (log_level_node && log_level_node.IsScalar() && !log_level_node.Scalar().empty()) {
          dst.set_level(log_level_node.Scalar());
        }

        if (nullptr != dump_existed_set) {
          dump_existed_set->insert("level");
        }

        const YAML::Node log_category_node = log_node["category"];
        if (!log_category_node) {
          continue;
        }
        if (log_category_node.IsMap()) {
          setup_load_category(log_category_node, *dst.mutable_category(), dump_existed_set, "");
        } else if (log_category_node.IsSequence()) {
          size_t sz = log_category_node.size();
          for (size_t j = 0; j < sz; ++j) {
            const YAML::Node cat_node = log_category_node[j];
            if (!cat_node || !cat_node.IsMap()) {
              continue;
            }
            setup_load_category(cat_node, *dst.mutable_category(), dump_existed_set, "");
          }
        }
#if defined(LIBATFRAME_UTILS_ENABLE_EXCEPTION) && LIBATFRAME_UTILS_ENABLE_EXCEPTION
      } catch (...) {  // NOLINT(bugprone-empty-catch)
        // Ignore error
      }
#endif
    }
  }
}

LIBATAPP_MACRO_API int app::trigger_event_on_forward_request(const message_sender_t &source, const message_t &msg) {
  if (source.remote != nullptr && atapp_endpoint::internal_accessor::is_replaced(*source.remote)) {
    atapp_endpoint::internal_accessor::defer_replaced_endpoint(*source.remote);
  }
  if (evt_on_forward_request_) {
    if (source.remote != nullptr) {
      atapp_endpoint::internal_accessor::touch(*source.remote);
    }
    return evt_on_forward_request_(std::ref(*this), source, msg);
  }

  return 0;
}

LIBATAPP_MACRO_API int app::trigger_event_on_forward_response(const message_sender_t &source, const message_t &msg,
                                                              int32_t error_code) {
  // 本地超时、关闭和发送失败使用本端 ID，不能为已替换的端点续期。
  if (source.remote && source.direct_source_id != 0 && source.direct_source_id != get_id() &&
      atapp_endpoint::internal_accessor::is_replaced(*source.remote)) {
    atapp_endpoint::internal_accessor::defer_replaced_endpoint(*source.remote);
  }
  if (evt_on_forward_response_) {
    if (source.remote != nullptr) {
      atapp_endpoint::internal_accessor::touch(*source.remote);
    }
    return evt_on_forward_response_(std::ref(*this), source, msg, error_code);
  }

  return 0;
}

LIBATAPP_MACRO_API void app::trigger_event_on_discovery_event(etcd_discovery_action_t action,
                                                              const etcd_discovery_node::ptr_t &discovery) {
  dispatch_discovery_event(action, discovery, true);
}

void app::flush_route_changes() {
  auto *changes = route_changes_;
  route_changes_ = nullptr;
  if (atbus_connector_ && changes != nullptr) {
    atbus_connector_->invalidate_routes(*changes);
  }
}

void app::dispatch_discovery_event(etcd_discovery_action_t action, const etcd_discovery_node::ptr_t &discovery,
                                   bool route_changed) {
  // 入参可能引用端点的 discovery_，回调期间换绑节点不能改变本次通知。
  const auto node = discovery;
  atapp_endpoint::ptr_t ep;
  if (node) {
    const atapp::protocol::atapp_discovery &discovery_info = node->get_discovery_info();
    if (action == etcd_discovery_action_t::kPut) {
      FWLOGINFO("app {}({}, type={}:{}) got a PUT discovery event({}({}, type={}:{}))", get_app_name(), get_app_id(),
                get_type_id(), get_type_name(), discovery_info.name(), discovery_info.id(), discovery_info.type_id(),
                discovery_info.type_name());
      ep = index_endpoint(node, false, route_changed);
      if (ep != nullptr) {
        // 批量 PUT 由路由失效流程统一分组唤醒，避免逐条抢先安排到下一帧。
        if (route_changed && !ep->has_connection_handle() && ep->get_pending_message_count() != 0 &&
            (route_changes_ == nullptr || !atbus_connector_ || discovery_info.id() == 0)) {
          atapp_endpoint::internal_accessor::request_connector_binding_retry(*ep);
        }
      }
    } else {
      FWLOGINFO("app {}({}, type={}:{}) got a DELETE discovery event({}({}, type={}:{})", get_app_name(), get_app_id(),
                get_type_id(), get_type_name(), discovery_info.name(), discovery_info.id(), discovery_info.type_id(),
                discovery_info.type_name());
    }
  }

  std::lock_guard<std::recursive_mutex> lock(connectors_lock_);
  // 重入时仍更新端点和索引，跳过本次连接器通知。
  if (check_flag(flag_t::kNotifyingDiscovery)) {
    // 不重入对外回调，但不能漏掉嵌套 PUT 引起的路由失效。
    if (route_changed && atbus_connector_ && node) {
      atbus_connector_->invalidate(node->get_discovery_info().id());
    }
    return;
  }
  flag_guard_t guard(*this, flag_t::kNotifyingDiscovery);
  for (std::list<std::shared_ptr<atapp_connector_impl>>::const_iterator iter = connectors_.begin();
       iter != connectors_.end(); ++iter) {
    if (*iter) {
      (*iter)->on_discovery_event(action, node, route_changed);
    }
  }
}

bool app::apply_topology_peer(const atfw::util::memory::strong_rc_ptr<protocol::atapp_topology_info> &info) {
  // PUT 是完整快照。即使省略 data，也要更新顶层进程信息并清空旧标签。
  auto data = atfw::util::memory::make_strong_rc<atbus::topology_data>();
  data->pid = info->pid();
  data->hostname = info->hostname();
  for (const auto &kv : info->data().label()) {
    data->labels.emplace(kv.first, kv.second);
  }
  auto registry = bus_node_ ? bus_node_->get_topology_registry() : nullptr;
  if (registry && !registry->update_peer(info->id(), info->upstream_id(), data)) {
    return false;
  }
  // 通知连接器可能重入，先移除已提交的等待项。
  pending_topology_.erase(info->id());
  if (atbus_connector_) {
    atbus_connector_->update_topology_peer(info->id(), info->upstream_id(), data);
  }
  return true;
}

LIBATAPP_MACRO_API void app::trigger_event_on_topology_event(
    etcd_watch_event action,
    const atfw::util::memory::strong_rc_ptr<atapp::protocol::atapp_topology_info> &topology_info,
    const etcd_data_version &) {
  if (!topology_info || topology_info->id() == 0) {
    return;
  }

  const auto id = topology_info->id();
  if (action == etcd_watch_event::kDelete) {
    pending_topology_.erase(id);
    if (id == get_app_id()) {
      return;
    }
    auto registry = bus_node_ ? bus_node_->get_topology_registry() : nullptr;
    if (registry) {
      registry->remove_peer(id);
    }
    if (atbus_connector_) {
      atbus_connector_->remove_topology_peer(id);
    }
  } else if (!apply_topology_peer(topology_info)) {
    // 父子互换时先收到新父边会临时成环。相同 PUT 会被缓存去重，必须等其他边变化后再试。
    pending_topology_[id] = topology_info;
    if (atbus_connector_) {
      atbus_connector_->invalidate(id);
    }
    FWLOGWARNING("defer topology edge {:#x} -> {:#x}", id, topology_info->upstream_id());
    return;
  }

  if (route_changes_ == nullptr) {
    retry_pending_topology();
  }
}

void app::retry_pending_topology() {
  // 成功提交可能解除前面的环，也可能在回调中改变等待表。没有进展时结束本轮。
  for (auto iter = pending_topology_.begin(); iter != pending_topology_.end();) {
    const auto info = iter->second;
    if (apply_topology_peer(info)) {
      iter = pending_topology_.begin();
    } else {
      ++iter;
    }
  }
}

int app::setup_signal() {
  // block signals
  app::last_instance_ = this;

  int ret = 0;
  char errmsg[4096] = {0};
  if (!internal_setup_signal_action(SIGTERM, _app_setup_signal_handle)) {
    FWLOGERROR("setup signal {} failed, errno: {} -> {}", "SIGTERM", atfw::util::platform::get_errno(),
               atfw::util::platform::get_strerrno(atfw::util::platform::get_errno(), gsl::make_span(errmsg)));
    ret = EN_ATAPP_ERR_SETUP_SIGNAL;
  }
  if (!internal_setup_signal_action(SIGINT, SIG_IGN)) {
    FWLOGERROR("setup signal {} failed, errno: {} -> {}", "SIGINT", atfw::util::platform::get_errno(),
               atfw::util::platform::get_strerrno(atfw::util::platform::get_errno(), gsl::make_span(errmsg)));
    ret = EN_ATAPP_ERR_SETUP_SIGNAL;
  }

#ifndef WIN32
  if (!internal_setup_signal_action(SIGQUIT, SIG_IGN)) {
    FWLOGERROR("setup signal {} failed, errno: {} -> {}", "SIGQUIT", atfw::util::platform::get_errno(),
               atfw::util::platform::get_strerrno(atfw::util::platform::get_errno(), gsl::make_span(errmsg)));
    ret = EN_ATAPP_ERR_SETUP_SIGNAL;
  }
  // lost parent process
  if (!internal_setup_signal_action(SIGHUP, SIG_IGN)) {
    FWLOGERROR("setup signal {} failed, errno: {} -> {}", "SIGHUP", atfw::util::platform::get_errno(),
               atfw::util::platform::get_strerrno(atfw::util::platform::get_errno(), gsl::make_span(errmsg)));
    ret = EN_ATAPP_ERR_SETUP_SIGNAL;
  }
  // close stdin, stdout or stderr
  if (!internal_setup_signal_action(SIGPIPE, SIG_IGN)) {
    FWLOGERROR("setup signal {} failed, errno: {} -> {}", "SIGPIPE", atfw::util::platform::get_errno(),
               atfw::util::platform::get_strerrno(atfw::util::platform::get_errno(), gsl::make_span(errmsg)));
    ret = EN_ATAPP_ERR_SETUP_SIGNAL;
  }
  // close tty
  if (!internal_setup_signal_action(SIGTSTP, SIG_IGN)) {
    FWLOGERROR("setup signal {} failed, errno: {} -> {}", "SIGTSTP", atfw::util::platform::get_errno(),
               atfw::util::platform::get_strerrno(atfw::util::platform::get_errno(), gsl::make_span(errmsg)));
    ret = EN_ATAPP_ERR_SETUP_SIGNAL;
  }
  // tty input
  if (!internal_setup_signal_action(SIGTTIN, SIG_IGN)) {
    FWLOGERROR("setup signal {} failed, errno: {} -> {}", "SIGTTIN", atfw::util::platform::get_errno(),
               atfw::util::platform::get_strerrno(atfw::util::platform::get_errno(), gsl::make_span(errmsg)));
    ret = EN_ATAPP_ERR_SETUP_SIGNAL;
  }
  // tty output
  if (!internal_setup_signal_action(SIGTTOU, SIG_IGN)) {
    FWLOGERROR("setup signal {} failed, errno: {} -> {}", "SIGTTOU", atfw::util::platform::get_errno(),
               atfw::util::platform::get_strerrno(atfw::util::platform::get_errno(), gsl::make_span(errmsg)));
    ret = EN_ATAPP_ERR_SETUP_SIGNAL;
  }
#endif

  return ret;
}

void app::setup_startup_log() {
  atfw::util::log::log_wrapper &wrapper = *WLOG_GETCAT(atfw::util::log::log_wrapper::categorize_t::DEFAULT);

  ::atframework::atapp::protocol::atapp_log std_log_cfg;
  ::atframework::atapp::protocol::atapp_log_category std_cat_cfg;
  ::atframework::atapp::protocol::atapp_log_sink std_sink_cfg;

  const auto stdout_sink_name = log_sink_maker::get_stdout_sink_name();
  const auto stderr_sink_name = log_sink_maker::get_stderr_sink_name();
  const auto syslog_sink_name = log_sink_maker::get_syslog_sink_name();

  for (std::list<std::string>::iterator iter = conf_.startup_log.begin(); iter != conf_.startup_log.end(); ++iter) {
    if ((*iter).empty() ||
        ((*iter).size() == stdout_sink_name.size() &&
         0 == UTIL_STRFUNC_STRNCASE_CMP(stdout_sink_name.data(), (*iter).c_str(), stdout_sink_name.size()))) {
      wrapper.add_sink(log_sink_maker::get_stdout_sink_reg()(
          wrapper, atfw::util::log::log_wrapper::categorize_t::DEFAULT, std_log_cfg, std_cat_cfg, std_sink_cfg));
    } else if ((*iter).size() == stderr_sink_name.size() &&
               0 == UTIL_STRFUNC_STRNCASE_CMP(stderr_sink_name.data(), (*iter).c_str(), stderr_sink_name.size())) {
      wrapper.add_sink(log_sink_maker::get_stderr_sink_reg()(
          wrapper, atfw::util::log::log_wrapper::categorize_t::DEFAULT, std_log_cfg, std_cat_cfg, std_sink_cfg));
    } else if ((*iter).size() == syslog_sink_name.size() &&
               0 == UTIL_STRFUNC_STRNCASE_CMP(syslog_sink_name.data(), (*iter).c_str(), syslog_sink_name.size())) {
      atfw::util::log::log_sink_file_backend file_sink(*iter);
      file_sink.set_rotate_size(100 * 1024 * 1024);  // Max 100 MB
      file_sink.set_flush_interval(1);
      wrapper.add_sink(file_sink);
    } else {
      atfw::util::log::log_sink_file_backend file_sink(*iter);
      file_sink.set_rotate_size(100 * 1024 * 1024);  // Max 100 MB
      file_sink.set_flush_interval(1);
      wrapper.add_sink(file_sink);
    }
  }

  if (wrapper.sink_size() == 0) {
    wrapper.add_sink(log_sink_maker::get_stdout_sink_reg()(wrapper, atfw::util::log::log_wrapper::categorize_t::DEFAULT,
                                                           std_log_cfg, std_cat_cfg, std_sink_cfg));
  }

  wrapper.init();
}

int app::setup_log() {
  atfw::util::cli::shell_stream ss(std::cerr);

  // register inner log module
  std::string log_sink_name = static_cast<std::string>(log_sink_maker::get_file_sink_name());
  if (log_reg_.find(log_sink_name) == log_reg_.end()) {
    log_reg_[log_sink_name] = log_sink_maker::get_file_sink_reg();
  }

  log_sink_name = static_cast<std::string>(log_sink_maker::get_stdout_sink_name());
  if (log_reg_.find(log_sink_name) == log_reg_.end()) {
    log_reg_[log_sink_name] = log_sink_maker::get_stdout_sink_reg();
  }

  log_sink_name = static_cast<std::string>(log_sink_maker::get_stderr_sink_name());
  if (log_reg_.find(log_sink_name) == log_reg_.end()) {
    log_reg_[log_sink_name] = log_sink_maker::get_stderr_sink_reg();
  }

  log_sink_name = static_cast<std::string>(log_sink_maker::get_syslog_sink_name());
  if (log_reg_.find(log_sink_name) == log_reg_.end()) {
    log_reg_[log_sink_name] = log_sink_maker::get_syslog_sink_reg();
  }

  if (false == is_running()) {
    // if inited, let all modules setup custom logger
    for (module_ptr_t &mod : modules_) {
      if (mod && mod->is_enabled()) {
        int res = mod->setup_log();
        if (0 != res) {
          FWLOGERROR("Setup log for module {} failed, result: {}", mod->name(), res);
          return res;
        }
      }
    }
  }

  conf_.previous_log.Clear();
  conf_.previous_log.Swap(&conf_.log);
  parse_log_configures_into(conf_.log, std::vector<gsl::string_view>{"atapp", "log"}, "ATAPP_LOG");
  for (int i = 0; i < conf_.log.category_size() && i < atfw::util::log::log_wrapper::categorize_t::MAX; ++i) {
    int32_t log_index = conf_.log.category(i).index();
    auto *logger = WLOG_GETCAT(log_index);
    if (nullptr == logger) {
      FWLOGERROR("Internal log index {} is invalid, please use {} to create custom logger", log_index,
                 "atfw::util::log::log_wrapper::create_user_logger(...)");
      continue;
    }

    setup_logger(*logger, conf_.log.level(), conf_.log.category(i));
  }

  return 0;
}

int app::setup_atbus() {
  int ret = 0, res = 0;
  if (bus_node_) {
    bus_node_->reset();
    bus_node_.reset();
  }

  bus_node_ = atbus::node::create();
  if (!bus_node_) {
    FWLOGERROR("create bus node failed.");
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }

  ev_loop_t *loop = get_evloop();
  conf_.bus_conf.ev_loop = loop;
  ret = bus_node_->init(conf_.id, &conf_.bus_conf);
  if (ret < 0) {
    FWLOGERROR("init bus node failed. ret: {}", ret);
    bus_node_.reset();
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }
  invoke_connectors(&atapp_connector_impl::reload);

  // setup all callbacks
  bus_node_->set_on_forward_request_handle([this](const atbus::node &n, const atbus::endpoint *ep,
                                                  const atbus::connection *conn, const ::atbus::message &m,
                                                  gsl::span<const unsigned char> data) -> int {
    return this->bus_evt_callback_on_forward_request(n, ep, conn, m, data);
  });

  // set logger
  for (int i = 0; i < conf_.log.category_size() && i < atfw::util::log::log_wrapper::categorize_t::MAX; ++i) {
    int32_t log_index = conf_.log.category(i).index();
    if (UTIL_STRFUNC_STRCASE_CMP(conf_.log.category(i).name().c_str(), "atbus") != 0) {
      continue;
    }

    auto *logger = WLOG_GETCAT(log_index);
    if (nullptr == logger) {
      continue;
    }

    setup_logger(*bus_node_->get_logger(), conf_.log.level(), conf_.log.category(i));
  }

  bus_node_->set_on_forward_response_handle(
      [this](const atbus::node &n, const atbus::endpoint *ep, const atbus::connection *conn,
             const ::atbus::message *m) -> int { return this->bus_evt_callback_on_forward_response(n, ep, conn, m); });

  bus_node_->set_on_register_handle(
      [this](const atbus::node &n, const atbus::endpoint *ep, const atbus::connection *conn, int status) -> int {
        return this->bus_evt_callback_on_register(n, ep, conn, status);
      });

  bus_node_->set_on_shutdown_handle([this](const atbus::node &n, int reason) -> int {
    // shutdown
    return this->bus_evt_callback_on_shutdown(n, reason);
  });

  bus_node_->set_on_available_handle([this](const atbus::node &n, int result) -> int {
    // available
    return this->bus_evt_callback_on_available(n, result);
  });

  bus_node_->set_on_invalid_connection_handle(
      [this](const atbus::node &n, const atbus::connection *conn, int error_code) -> int {
        return this->bus_evt_callback_on_invalid_connection(n, conn, error_code);
      });

  bus_node_->set_on_custom_command_request_handle(
      [this](const atbus::node &n, const atbus::endpoint *ep, const atbus::connection *conn, atbus::bus_id_t bus_id,
             gsl::span<gsl::span<const unsigned char>> request_body, std::list<std::string> &response_body) -> int {
        return this->bus_evt_callback_on_custom_command_request(n, ep, conn, bus_id, request_body, response_body);
      });

  bus_node_->set_on_new_connection_handle([this](const atbus::node &n, const atbus::connection *conn) -> int {
    return this->bus_evt_callback_on_new_connection(n, conn);
  });
  bus_node_->set_on_close_connection_handle(
      [this](const atbus::node &n, const atbus::endpoint *ep, const atbus::connection *conn) -> int {
        return this->bus_evt_callback_on_close_connection(n, ep, conn);
      });
  bus_node_->set_on_add_endpoint_handle([this](const atbus::node &n, atbus::endpoint *ep, int error_code) -> int {
    return this->bus_evt_callback_on_add_endpoint(n, ep, error_code);
  });

  bus_node_->set_on_remove_endpoint_handle([this](const atbus::node &n, atbus::endpoint *ep, int error_code) -> int {
    return this->bus_evt_callback_on_remove_endpoint(n, ep, error_code);
  });

  // init listen
  for (int i = 0; i < conf_.origin.bus().listen_size(); ++i) {
    res = listen(conf_.origin.bus().listen(i));
    if (res < 0) {
#ifdef _WIN32
      if (EN_ATBUS_ERR_SHM_GET_FAILED == res) {
        FWLOGERROR(
            "Using global shared memory require SeCreateGlobalPrivilege, try to run as Administrator.\nWe will ignore "
            "{} this time.",
            conf_.origin.bus().listen(i));
        atfw::util::cli::shell_stream ss(std::cerr);
        ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED
             << "Using global shared memory require SeCreateGlobalPrivilege, try to run as Administrator." << '\n'
             << "We will ignore " << conf_.origin.bus().listen(i) << " this time." << '\n';

        // res = 0; // Value stored to 'res' is never read
      } else {
#endif
        FWLOGERROR("bus node listen {} failed. res: {}", conf_.origin.bus().listen(i), res);
        if (EN_ATBUS_ERR_PIPE_ADDR_TOO_LONG == res) {
          atbus::channel::channel_address_t address;
          atbus::channel::make_address(conf_.origin.bus().listen(i), address);
          std::string abs_path = atfw::util::file_system::get_abs_path(address.host.c_str());
          FWLOGERROR("listen pipe socket {}, but the length ({}) exceed the limit {}", abs_path, abs_path.size(),
                     atbus::channel::io_stream_get_max_unix_socket_length());
        }
        ret = res;
#ifdef _WIN32
      }
#endif
    }
  }

  if (ret < 0) {
    FWLOGERROR("bus node listen failed");
    bus_node_.reset();
    return ret;
  }

  // start
  ret = bus_node_->start();
  if (ret < 0) {
    FWLOGERROR("bus node start failed, ret: {}", ret);
    bus_node_.reset();
    return ret;
  }

  // if has father node, block and connect to father node
  if (atbus::node::state_t::kConnectingUpstream == bus_node_->get_state() ||
      atbus::node::state_t::kLostUpstream == bus_node_->get_state()) {
    while (nullptr == bus_node_->get_upstream_endpoint()) {
      if (check_flag(flag_t::kTimeout)) {
        FWLOGERROR("connection to parent node {} timeout", conf_.bus_conf.upstream_address);
        ret = -1;
        break;
      }

      flag_guard_t in_callback_guard(*this, flag_t::kInCallback);
      uv_run(loop, UV_RUN_ONCE);
    }

    if (ret < 0) {
      FWLOGERROR("connect to parent node failed");
      bus_node_.reset();
      return ret;
    }
  }

  return 0;
}

int app::setup_curl_multi() {
  // init curl
  curl_multi_guard_ = create_curl_multi_guard();
  if (curl_multi_guard_ == nullptr) {
    FWLOGERROR("init curl multi guard failed");
    return -1;
  }

  atfw::util::network::http_request::curl_share_options share_options;
  atfw::util::network::http_request::curl_multi_options multi_options;
  multi_options.ev_loop = get_bus_node()->get_evloop();
  // Share DNS cache, connection, TLS sessions and etc.
  atfw::util::network::http_request::create_curl_share(share_options, multi_options.share_context);
  atfw::util::network::http_request::create_curl_multi(multi_options, curl_multi_);
  if (!curl_multi_) {
    FWLOGERROR("create curl multi instance failed.");
    return -1;
  }
  return 0;
}

void app::close_timer(timer_ptr_t &t) {
  // if timer is maintained by a RAII guard, just ignore.
  if (t) {
    uv_timer_stop(&t->timer);
    t->timer.data = new timer_ptr_t(t);
    uv_close(reinterpret_cast<uv_handle_t *>(&t->timer), _app_close_timer_handle);

    t.reset();
  }
}

namespace {
static void _app_tick_timer_handle(uv_timer_t *handle) {
  if (nullptr != handle && nullptr != handle->data) {
    std::chrono::system_clock::time_point start_timer = std::chrono::system_clock::now();

    app *self = reinterpret_cast<app *>(handle->data);

    // insert timer again, just like uv_timer_again
    std::chrono::system_clock::duration timer_interval = self->get_configure_timer_interval();

    self->tick();

    std::chrono::system_clock::time_point end_timer = std::chrono::system_clock::now();
    std::chrono::system_clock::duration tick_cost = end_timer - start_timer;
    self->produce_tick_timer_compensation(end_timer - start_timer);

    // It may take a long time to process the tick, so update the time after the tick
    uv_update_time(handle->loop);

    if (tick_cost > timer_interval) {
      uv_timer_start(handle, _app_tick_timer_handle, self->consume_tick_timer_compensation(), 0);
    } else {
      uv_timer_start(handle, _app_tick_timer_handle,
                     chrono_to_libuv_duration(timer_interval - tick_cost) + self->consume_tick_timer_compensation(), 0);
    }
  } else {
    uv_timer_start(handle, _app_tick_timer_handle, 256, 0);
  }
}
}  // namespace

int app::setup_tick_timer() {
  close_timer(tick_timer_.tick_timer);

  FWLOGINFO("setup tick interval to {}ms.", chrono_to_libuv_duration(conf_.timer_tick_interval));

  timer_ptr_t timer = std::make_shared<timer_info_t>();
  ev_loop_t *loop = get_evloop();
  assert(loop);
  uv_timer_init(loop, &timer->timer);
  timer->timer.data = this;

  int res =
      uv_timer_start(&timer->timer, _app_tick_timer_handle, chrono_to_libuv_duration(conf_.timer_tick_interval), 0);
  if (0 == res) {
    tick_timer_.tick_timer = timer;
  } else {
    FWLOGERROR("setup tick timer failed, res: {}", res);

    timer->timer.data = new timer_ptr_t(timer);
    uv_close(reinterpret_cast<uv_handle_t *>(&timer->timer), _app_close_timer_handle);

    return EN_ATAPP_ERR_SETUP_TIMER;
  }

  return 0;
}

bool app::setup_timeout_timer(const ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::Duration &duration) {
  if (tick_timer_.timeout_timer) {
    return false;
  }

  if (nullptr == get_evloop()) {
    return false;
  }

  timer_ptr_t timer = std::make_shared<timer_info_t>();
  uv_timer_init(get_evloop(), &timer->timer);
  timer->timer.data = this;

  int res =
      uv_timer_start(&timer->timer, ev_stop_timeout, chrono_to_libuv_duration(duration, ATAPP_DEFAULT_STOP_TIMEOUT), 0);
  if ATFW_UTIL_LIKELY_CONDITION (0 == res) {
    tick_timer_.timeout_timer = timer;

    return true;
  } else {
    FWLOGERROR("setup timeout timer failed, res: {}", res);
    set_flag(flag_t::kTimeout, false);

    timer->timer.data = new timer_ptr_t(timer);
    uv_close(reinterpret_cast<uv_handle_t *>(&timer->timer), _app_close_timer_handle);

    return false;
  }
}

bool app::write_pidfile(int pid) {
  if (!conf_.pid_file.empty()) {
    std::fstream pid_file;
    pid_file.open(conf_.pid_file.c_str(), std::ios::out | std::ios::trunc);
    if (!pid_file.is_open()) {
      atfw::util::cli::shell_stream ss(std::cerr);
      ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED << "open and write pid file " << conf_.pid_file
           << " failed" << '\n';
      FWLOGERROR("open and write pid file {} failed", conf_.pid_file);
      // Failed and skip running
      return false;
    }
    // Write 0 when start failed
    if (pid < 0) {
      pid_file << 0;
    } else {
      pid_file << pid;
    }
    pid_file.close();
  }

  return true;
}

bool app::cleanup_pidfile() {
  if (conf_.origin.remove_pidfile_after_exit() && !conf_.pid_file.empty()) {
    std::fstream pid_file;

    pid_file.open(conf_.pid_file.c_str(), std::ios::in);
    if (!pid_file.is_open()) {
      atfw::util::cli::shell_stream ss(std::cerr);
      ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED << "try to remove pid file " << conf_.pid_file
           << " failed" << '\n';

      // failed and skip running
      return false;
    }
    int pid = 0;
    pid_file >> pid;
    pid_file.close();

    if (pid != atbus::node::get_pid()) {
      atfw::util::cli::shell_stream ss(std::cerr);
      ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_YELLOW << "skip remove pid file " << conf_.pid_file
           << ". because it has pid " << pid << ", but our pid is " << atbus::node::get_pid() << '\n';

      return false;
    }
    return atfw::util::file_system::remove(conf_.pid_file.c_str());
  }

  return true;
}

std::string app::get_startup_error_file_path() const {
  if (conf_.start_error_file.empty()) {
    auto last_dot = conf_.pid_file.find_last_of('.');
    if (last_dot != std::string::npos) {
      return conf_.pid_file.substr(0, last_dot) + ".startup-error";
    }
    return conf_.pid_file + ".startup-error";
  }
  return conf_.start_error_file;
}

bool app::write_startup_error_file(int error_code) {
  std::string start_error_file = get_startup_error_file_path();
  if (start_error_file.empty()) {
    return false;
  }

  std::fstream startup_error_file;
  startup_error_file.open(start_error_file.c_str(), std::ios::out | std::ios::trunc);
  if (!startup_error_file.is_open()) {
    atfw::util::cli::shell_stream ss(std::cerr);
    ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED << "open and write startup error file "
         << start_error_file << " failed" << '\n';
    FWLOGERROR("open and write startup error file{} failed", start_error_file);
    // Failed and skip running
    return false;
  }
  startup_error_file << error_code;
  startup_error_file.close();

  return true;
}

bool app::cleanup_startup_error_file() {
  std::string start_error_file = get_startup_error_file_path();
  if (start_error_file.empty()) {
    return true;
  }

  if (!atfw::util::file_system::is_exist(start_error_file.c_str())) {
    return true;
  }

  return atfw::util::file_system::remove(start_error_file.c_str());
}

void app::print_help() {
  atfw::util::cli::shell_stream shls(std::cout);

  shls() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_YELLOW
         << atfw::util::cli::shell_font_style::SHELL_FONT_SPEC_BOLD << "Usage: " << conf_.execute_path
         << " <options> <command> [command paraters...]" << '\n';
  shls() << get_option_manager()->get_help_msg() << '\n' << '\n';

  if (!(get_command_manager()->empty() && get_command_manager()->children_empty())) {
    shls() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_YELLOW
           << atfw::util::cli::shell_font_style::SHELL_FONT_SPEC_BOLD << "Custom command help:" << '\n';
    shls() << get_command_manager()->get_help_msg() << '\n';
  }
}

bool app::match_gateway_scope(const atapp::protocol::atapp_gateway &checked) const noexcept {
  if (checked.match_scope().empty()) {
    return true;
  }

  return checked.match_scope() == get_metadata().scope();
}

bool app::match_gateway_hosts(const atapp::protocol::atapp_gateway &checked) noexcept {
  bool has_matched_value = false;
  bool has_valid_conf = false;
  for (int i = 0; !has_matched_value && i < checked.match_hosts_size(); ++i) {
    if (checked.match_hosts(i).empty()) {
      continue;
    }
    has_valid_conf = true;
    has_matched_value = checked.match_hosts(i) == atbus::node::get_hostname();
  }

  return !has_valid_conf || has_matched_value;
}

bool app::match_gateway_namespace(const atapp::protocol::atapp_gateway &checked) const noexcept {
  bool has_matched_value = false;
  bool has_valid_conf = false;
  for (int i = 0; !has_matched_value && i < checked.match_namespaces_size(); ++i) {
    if (checked.match_namespaces(i).empty()) {
      continue;
    }
    has_valid_conf = true;
    has_matched_value = checked.match_namespaces(i) == get_metadata().namespace_name();
  }

  return !has_valid_conf || has_matched_value;
}

bool app::match_gateway_labels(const atapp::protocol::atapp_gateway &checked) const noexcept {
  ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::Map<std::string, std::string>::const_iterator iter =
      checked.match_labels().begin();
  for (; iter != checked.match_labels().end(); ++iter) {
    if (iter->first.empty() || iter->second.empty()) {
      continue;
    }

    ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::Map<std::string, std::string>::const_iterator self_label_iter =
        get_metadata().labels().find(iter->first);
    if (self_label_iter == get_metadata().labels().end()) {
      return false;
    }
    if (self_label_iter->second != iter->second) {
      return false;
    }
  }

  return true;
}

LIBATAPP_MACRO_API app::custom_command_sender_t app::get_custom_command_sender(atfw::util::cli::callback_param params) {
  custom_command_sender_t ret{};
  ret.self = nullptr;
  ret.response = nullptr;
  if (nullptr != params.get_ext_param()) {
    ret = *reinterpret_cast<custom_command_sender_t *>(params.get_ext_param());
  }

  return ret;
}

LIBATAPP_MACRO_API bool app::add_custom_command_rsp(atfw::util::cli::callback_param params,
                                                    const std::string &rsp_text) {
  custom_command_sender_t sender = get_custom_command_sender(params);
  if (nullptr == sender.response) {
    return false;
  }

  sender.response->push_back(rsp_text);
  return true;
}

LIBATAPP_MACRO_API void app::split_ids_by_string(const char *in, std::vector<app_id_t> &out) {
  if (nullptr == in) {
    return;
  }

  out.reserve(8);

  while (nullptr != in && *in) {
    // skip spaces
    if (' ' == *in || '\t' == *in || '\r' == *in || '\n' == *in) {
      ++in;
      continue;
    }

    out.push_back(::atfw::util::string::to_int<app_id_t>(in));

    for (; nullptr != in && *in && '.' != *in; ++in) {
    }
    // skip dot and ready to next segment
    if (nullptr != in && *in && '.' == *in) {
      ++in;
    }
  }
}

LIBATAPP_MACRO_API app_id_t app::convert_app_id_by_string(const char *id_in, const std::vector<app_id_t> &mask_in) {
  if (nullptr == id_in || 0 == *id_in) {
    return 0;
  }

  bool id_in_is_number = true;
  if (!mask_in.empty()) {
    for (const char *check_char = id_in; *check_char && id_in_is_number; ++check_char) {
      if ('.' == *check_char) {
        id_in_is_number = false;
      }
    }
  }

  if (id_in_is_number) {
    return ::atfw::util::string::to_int<app_id_t>(id_in);
  }

  std::vector<app_id_t> ids;
  split_ids_by_string(id_in, ids);
  app_id_t ret = 0;
  for (size_t i = 0; i < ids.size() && i < mask_in.size(); ++i) {
    ret <<= mask_in[i];
    ret |= (ids[i] & ((static_cast<app_id_t>(1) << mask_in[i]) - 1));
  }

  return ret;
}

LIBATAPP_MACRO_API app_id_t app::convert_app_id_by_string(const char *id_in, const char *mask_in) {
  if (nullptr == id_in || 0 == *id_in) {
    return 0;
  }

  std::vector<app_id_t> mask;
  split_ids_by_string(mask_in, mask);
  return convert_app_id_by_string(id_in, mask);
}

LIBATAPP_MACRO_API std::string app::convert_app_id_to_string(app_id_t id_in, const std::vector<app_id_t> &mask_in,
                                                             bool hex) {
  std::vector<app_id_t> ids;
  ids.resize(mask_in.size(), 0);

  for (size_t i = 0; i < mask_in.size(); ++i) {
    size_t idx = mask_in.size() - i - 1;
    ids[idx] = id_in & ((static_cast<app_id_t>(1) << mask_in[idx]) - 1);
    id_in >>= mask_in[idx];
  }

  std::stringstream ss;
  if (hex) {
    ss << std::hex;
  }

  for (size_t i = 0; i < ids.size(); ++i) {
    if (0 != i) {
      ss << ".";
    }

    if (hex) {
      ss << "0x";
    }
    ss << ids[i];
  }

  return ss.str();
}

LIBATAPP_MACRO_API std::string app::convert_app_id_to_string(app_id_t id_in, const char *mask_in, bool hex) {
  std::vector<app_id_t> mask;
  split_ids_by_string(mask_in, mask);
  return convert_app_id_to_string(id_in, mask, hex);
}

LIBATAPP_MACRO_API app *app::get_last_instance() { return last_instance_; }

int app::prog_option_handler_help(atfw::util::cli::callback_param /*params*/, atfw::util::cli::cmd_option * /*opt_mgr*/,
                                  atfw::util::cli::cmd_option_ci * /*cmd_mgr*/) {
  mode_ = mode_t::kHelp;
  return 0;
}

int app::prog_option_handler_version(atfw::util::cli::callback_param /*params*/) {
  mode_ = mode_t::kInfo;
  printf("%s", get_build_version().c_str());
  return 0;
}

int app::prog_option_handler_set_id(atfw::util::cli::callback_param params) {
  if (params.get_params_number() > 0) {
    conf_.id_cmd = expand_environment_expression(params[0]->to_string());
  } else {
    atfw::util::cli::shell_stream ss(std::cerr);
    ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED << "-id require 1 parameter" << '\n';
  }

  return 0;
}

int app::prog_option_handler_set_id_mask(atfw::util::cli::callback_param params) {
  if (params.get_params_number() > 0) {
    conf_.id_mask.clear();
    split_ids_by_string(expand_environment_expression(params[0]->to_string()).c_str(), conf_.id_mask);
  } else {
    atfw::util::cli::shell_stream ss(std::cerr);
    ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED << "-id-mask require 1 parameter" << '\n';
  }

  return 0;
}

int app::prog_option_handler_set_conf_file(atfw::util::cli::callback_param params) {
  if (params.get_params_number() > 0) {
    conf_.conf_file = expand_environment_expression(params[0]->to_cpp_string());
  } else {
    atfw::util::cli::shell_stream ss(std::cerr);
    ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED << "-c, --conf, --config require 1 parameter"
         << '\n';
  }

  return 0;
}

int app::prog_option_handler_set_pid(atfw::util::cli::callback_param params) {
  if (params.get_params_number() > 0) {
    conf_.pid_file = expand_environment_expression(params[0]->to_cpp_string());
  } else {
    atfw::util::cli::shell_stream ss(std::cerr);
    ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED << "-p, --pid require 1 parameter" << '\n';
  }

  return 0;
}

int app::prog_option_handler_upgrade_mode(atfw::util::cli::callback_param /*params*/) {
  conf_.upgrade_mode = true;
  return 0;
}

int app::prog_option_handler_set_startup_log(atfw::util::cli::callback_param params) {
  for (atfw::util::cli::cmd_option_list::size_type i = 0; i < params.get_params_number(); ++i) {
    conf_.startup_log.push_back(expand_environment_expression(params[i]->to_cpp_string()));
  }
  return 0;
}

int app::prog_option_handler_set_startup_error_file(atfw::util::cli::callback_param params) {
  if (params.get_params_number() > 0) {
    conf_.start_error_file = expand_environment_expression(params[0]->to_cpp_string());
  } else {
    atfw::util::cli::shell_stream ss(std::cerr);
    ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED << "--startup-error-file require 1 parameter"
         << '\n';
  }

  return 0;
}

int app::prog_option_handler_start(atfw::util::cli::callback_param /*params*/) {
  mode_ = mode_t::kStart;
  return 0;
}

int app::prog_option_handler_stop(atfw::util::cli::callback_param /*params*/) {
  mode_ = mode_t::kStop;
  last_command_.clear();
  last_command_.push_back("stop");
  if (conf_.upgrade_mode) {
    last_command_.push_back("--upgrade");
  }
  return 0;
}

int app::prog_option_handler_reload(atfw::util::cli::callback_param /*params*/) {
  mode_ = mode_t::kReload;
  last_command_.clear();
  last_command_.push_back("reload");
  if (conf_.upgrade_mode) {
    last_command_.push_back("--upgrade");
  }
  return 0;
}

int app::prog_option_handler_run(atfw::util::cli::callback_param params) {
  mode_ = mode_t::kCustom;
  for (size_t i = 0; i < params.get_params_number(); ++i) {
    last_command_.push_back(params[i]->to_cpp_string());
  }

  if (0 == params.get_params_number()) {
    mode_ = mode_t::kInfo;
    atfw::util::cli::shell_stream ss(std::cerr);
    ss() << atfw::util::cli::shell_font_style::SHELL_FONT_COLOR_RED << "run must follow a command" << '\n';
  }
  return 0;
}

void app::setup_option(int argc, const char *argv[], void *priv_data) {
  assert(argc > 0);

  atfw::util::cli::cmd_option::ptr_type opt_mgr = get_option_manager();
  atfw::util::cli::cmd_option_ci::ptr_type cmd_mgr = get_command_manager();
  // show help and exit
  opt_mgr->bind_cmd("-h, --help, help", &app::prog_option_handler_help, this, opt_mgr.get(), cmd_mgr.get())
      ->set_help_msg("-h. --help, help                       show this help message.");

  // show version and exit
  opt_mgr->bind_cmd("-v, --version", &app::prog_option_handler_version, this)
      ->set_help_msg("-v, --version                          show version and exit.");

  // set app bus id
  opt_mgr->bind_cmd("-id", &app::prog_option_handler_set_id, this)
      ->set_help_msg("-id <bus id>                           set app bus id.");
  // set app bus id
  opt_mgr->bind_cmd("-id-mask", &app::prog_option_handler_set_id_mask, this)
      ->set_help_msg(
          "-id-mask <bit number of bus id mask>   set app bus id mask(example: 8.8.8.8, and then -id 1.2.3.4 is just "
          "like "
          "-id 0x01020304).");

  // set configure file path
  opt_mgr->bind_cmd("-c, --conf, --config", &app::prog_option_handler_set_conf_file, this)
      ->set_help_msg("-c, --conf, --config <file path>       set configure file path.");

  // set app pid file
  opt_mgr->bind_cmd("-p, --pid", &app::prog_option_handler_set_pid, this)
      ->set_help_msg("-p, --pid <pid file>                   set where to store pid.");

  // set configure file path
  opt_mgr->bind_cmd("--upgrade", &app::prog_option_handler_upgrade_mode, this)
      ->set_help_msg("--upgrade                              set upgrade mode.");

  opt_mgr->bind_cmd("--startup-log", &app::prog_option_handler_set_startup_log, this)
      ->set_help_msg("--startup-log                          where to write start up log(file name or stdout/stderr).");

  // set startup error file
  opt_mgr->bind_cmd("--startup-error-file", &app::prog_option_handler_set_startup_error_file, this)
      ->set_help_msg("--startup-error-file <file path>       set where to store startup error code.");

  // start server
  opt_mgr->bind_cmd("start", &app::prog_option_handler_start, this)
      ->set_help_msg("start                                  start mode.");

  // stop server
  opt_mgr->bind_cmd("stop", &app::prog_option_handler_stop, this)
      ->set_help_msg("stop                                   send stop command to server.");

  // reload all configures
  opt_mgr->bind_cmd("reload", &app::prog_option_handler_reload, this)
      ->set_help_msg("reload                                 send reload command to server.");

  // run custom command
  opt_mgr->bind_cmd("run", &app::prog_option_handler_run, this)
      ->set_help_msg("run <command> [parameters...]          send custom command and parameters to server.");

  conf_.execute_path = argv[0];
  // fill app version data
  if (conf_.app_version.empty()) {
    std::vector<std::string> out;
    atfw::util::file_system::split_path(out, conf_.execute_path);
    std::stringstream ss;
    if (out.empty()) {
      ss << conf_.execute_path;
    } else {
      ss << out[out.size() - 1];
    }
    ss << " with libatapp " << LIBATAPP_VERSION;
    conf_.app_version = ss.str();
  }
  opt_mgr->start(argc - 1, &argv[1], false, priv_data);
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
int app::app::command_handler_start(atfw::util::cli::callback_param /*params*/) {
  // add_custom_command_rsp(params, "success");
  // do nothing
  return 0;
}

int app::command_handler_stop(atfw::util::cli::callback_param params) {
  char msg[256] = {0};
  LOG_WRAPPER_FWAPI_FORMAT_TO_N(msg, sizeof(msg), "app node {:#x} run stop command success", get_app_id());
  FWLOGINFO("{}", msg);
  add_custom_command_rsp(params, msg);

  bool enable_upgrade_mode = false;
  for (atfw::util::cli::cmd_option_list::size_type i = 0; i < params.get_params_number(); ++i) {
    if (params[i]->to_cpp_string() == "--upgrade") {
      enable_upgrade_mode = true;
    }
  }
  conf_.upgrade_mode = enable_upgrade_mode;
  return stop();
}

int app::command_handler_reload(atfw::util::cli::callback_param params) {
  bool enable_upgrade_mode = false;
  for (atfw::util::cli::cmd_option_list::size_type i = 0; i < params.get_params_number(); ++i) {
    if (params[i]->to_cpp_string() == "--upgrade") {
      enable_upgrade_mode = true;
    }
  }
  conf_.upgrade_mode = enable_upgrade_mode;

  std::chrono::system_clock::time_point previous_timepoint = std::chrono::system_clock::now();
  int ret = reload();
  std::chrono::system_clock::time_point current_timepoint = std::chrono::system_clock::now();

  for (auto &reload_module : stats_.module_reload) {
    if (ret >= 0 && reload_module.result < 0) {
      ret = reload_module.result;
    }
  }

  char msg[1024];
  if (ret >= 0) {
    for (auto &reload_module : stats_.module_reload) {
      const char *module_name = reload_module.module ? reload_module.module->name() : "[UNKNOWN]";
      auto format_result = LOG_WRAPPER_FWAPI_FORMAT_TO_N(
          msg, sizeof(msg), "app {}({:#x}) module {}({}) reload cost {}us, result: {}", get_app_name(), get_app_id(),
          module_name, reinterpret_cast<const void *>(reload_module.module.get()),
          std::chrono::duration_cast<std::chrono::microseconds>(reload_module.cost).count(), reload_module.result);
      if (format_result.size > 0 && static_cast<size_t>(format_result.size) < sizeof(msg)) {
        msg[static_cast<size_t>(format_result.size)] = 0;
      } else {
        msg[sizeof(msg) - 1] = 0;
      }
      FWLOGINFO("{}", msg);
      add_custom_command_rsp(params, msg);
    }
    {
      auto format_result = LOG_WRAPPER_FWAPI_FORMAT_TO_N(
          msg, sizeof(msg), "app {}({:#x}) run reload command success.({}us)", get_app_name(), get_app_id(),
          std::chrono::duration_cast<std::chrono::microseconds>(current_timepoint - previous_timepoint).count());
      if (format_result.size > 0 && static_cast<size_t>(format_result.size) < sizeof(msg)) {
        msg[static_cast<size_t>(format_result.size)] = 0;
      } else {
        msg[sizeof(msg) - 1] = 0;
      }
    }
    FWLOGINFO("{}", msg);
  } else {
    for (auto &reload_module : stats_.module_reload) {
      const char *module_name = reload_module.module ? reload_module.module->name() : "[UNKNOWN]";
      auto format_result = LOG_WRAPPER_FWAPI_FORMAT_TO_N(
          msg, sizeof(msg), "app {}({:#x}) module {}({}) reload cost {}us, result: {}", get_app_name(), get_app_id(),
          module_name, reinterpret_cast<const void *>(reload_module.module.get()),
          std::chrono::duration_cast<std::chrono::microseconds>(reload_module.cost).count(), reload_module.result);
      if (format_result.size > 0 && static_cast<size_t>(format_result.size) < sizeof(msg)) {
        msg[static_cast<size_t>(format_result.size)] = 0;
      } else {
        msg[sizeof(msg) - 1] = 0;
      }
      FWLOGWARNING("{}", msg);
      add_custom_command_rsp(params, msg);
    }

    {
      auto format_result = LOG_WRAPPER_FWAPI_FORMAT_TO_N(
          msg, sizeof(msg), "app {}({:#x}) run reload command failed.({}us)", get_app_name(), get_app_id(),
          std::chrono::duration_cast<std::chrono::microseconds>(current_timepoint - previous_timepoint).count());
      if (format_result.size > 0 && static_cast<size_t>(format_result.size) < sizeof(msg)) {
        msg[static_cast<size_t>(format_result.size)] = 0;
      } else {
        msg[sizeof(msg) - 1] = 0;
      }
    }
    FWLOGERROR("{}", msg);
  }
  add_custom_command_rsp(params, msg);
  return ret;
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
int app::command_handler_invalid(atfw::util::cli::callback_param params) {
  char msg[256] = {0};
  std::stringstream args;
  for (atfw::util::cli::cmd_option_list::cmd_array_type::const_iterator iter = params.get_cmd_array().begin();
       iter != params.get_cmd_array().end(); ++iter) {
    args << " \"" << iter->first << '"';
  }
  for (size_t i = 0; i < params.get_params_number(); ++i) {
    if (params[i]) {
      args << " \"" << params[i]->to_cpp_string() << '"';
    }
  }
  LOG_WRAPPER_FWAPI_FORMAT_TO_N(msg, sizeof(msg), "receive invalid command :{}", args.str());
  FWLOGERROR("{}", msg);
  add_custom_command_rsp(params, msg);
  return 0;
}

int app::command_handler_disable_discovery(atfw::util::cli::callback_param params) {
  if (!internal_module_service_discovery_) {
    const char *msg = "Service discovery module not initialized, skip command.";
    FWLOGERROR("{}", msg);
    add_custom_command_rsp(params, msg);
  } else if (internal_module_service_discovery_->is_discovery_enabled()) {
    internal_module_service_discovery_->disable_discovery();
    const char *msg = "Service discovery context is disabled now.";
    FWLOGINFO("{}", msg);
    add_custom_command_rsp(params, msg);
  } else {
    const char *msg = "Service discovery context is already disabled, skip command.";
    FWLOGERROR("{}", msg);
    add_custom_command_rsp(params, msg);
  }
  return 0;
}

int app::command_handler_enable_discovery(atfw::util::cli::callback_param params) {
  if (!internal_module_service_discovery_) {
    const char *msg = "Service discovery module not initialized, skip command.";
    FWLOGERROR("{}", msg);
    add_custom_command_rsp(params, msg);
  } else if (internal_module_service_discovery_->is_discovery_enabled()) {
    const char *msg = "Service discovery context is already enabled, skip command.";
    FWLOGERROR("{}", msg);
    add_custom_command_rsp(params, msg);
  } else {
    internal_module_service_discovery_->enable_discovery();
    if (internal_module_service_discovery_->is_discovery_enabled()) {
      const char *msg = "Service discovery context is enabled now.";
      FWLOGINFO("{}", msg);
      add_custom_command_rsp(params, msg);
    } else {
      const char *msg = "Service discovery context can not be enabled, maybe need configure etcd.hosts.";
      FWLOGERROR("{}", msg);
      add_custom_command_rsp(params, msg);
    }
  }

  return 0;
}

int app::command_handler_list_discovery(atfw::util::cli::callback_param params) {
  if (!internal_module_service_discovery_) {
    const char *msg = "Service discovery module not initialized.";
    add_custom_command_rsp(params, msg);
  } else {
    size_t start_idx = 0;
    size_t end_idx = 0;
    if (params.get_params_number() > 0) {
      start_idx = static_cast<size_t>(params[0]->to_uint64());
    }
    if (params.get_params_number() > 1) {
      end_idx = static_cast<size_t>(params[1]->to_uint64());
    }

    const std::vector<etcd_discovery_node::ptr_t> &nodes =
        internal_module_service_discovery_->get_global_discovery().get_sorted_nodes();
    for (size_t i = start_idx; i < nodes.size() && (0 == end_idx || i < end_idx); ++i) {
      if (!nodes[i]) {
        continue;
      }
      const atapp::protocol::atapp_discovery &node_info = nodes[i]->get_discovery_info();
      add_custom_command_rsp(
          params, LOG_WRAPPER_FWAPI_FORMAT("node -> private data: {}, destroy event: {}, hash: {:016x}{:016x}, {}",
                                           reinterpret_cast<const void *>(nodes[i]->get_private_data_ptr()),
                                           (nodes[i]->get_on_destroy() ? "ON" : "OFF"), nodes[i]->get_name_hash().first,
                                           nodes[i]->get_name_hash().second, rapidjson_loader_stringify(node_info)));
    }
  }

  return 0;
}

int app::bus_evt_callback_on_forward_request(const atbus::node &, const atbus::endpoint *, const atbus::connection *,
                                             const atbus::message &msg, gsl::span<const unsigned char> buffer) {
  const auto *head = msg.get_head();
  app_id_t source_bus_id = head == nullptr ? 0 : head->source_bus_id();
  if (atbus::message_body_type::kDataTransformReq != msg.get_body_type() || 0 == source_bus_id) {
    FWLOGERROR("receive a message from unknown source {} or invalid body case", source_bus_id);
    return EN_ATBUS_ERR_BAD_DATA;
  }

  app_id_t from_id = msg.body().data_transform_req().from();
  app::message_t message;
  message.data = buffer;
  message.metadata = nullptr;
  message.message_sequence = head == nullptr ? 0 : head->sequence();
  message.type = head == nullptr ? 0 : head->type();

  app::message_sender_t sender;
  sender.direct_source_id = source_bus_id;
  sender.id = from_id;
  sender.remote = get_endpoint(from_id);
  if (nullptr != sender.remote) {
    sender.name = sender.remote->get_name();
  }

  int res = trigger_event_on_forward_request(sender, message);
  if (res < 0) {
    FWLOGERROR("{} forward data {}(type={}, sequence={}) bytes failed, error code: {}",
               atbus_connector_ ? atbus_connector_->name() : "[null]", buffer.size(), message.type,
               message.message_sequence, res);
  } else {
    FWLOGDEBUG("{} forward data {}(type={}, sequence={}) bytes success, result code: {}",
               atbus_connector_ ? atbus_connector_->name() : "[null]", buffer.size(), message.type,
               message.message_sequence, res);
  }

  ++stats_.last_proc_event_count;
  return 0;
}

int app::bus_evt_callback_on_forward_response(const atbus::node &, const atbus::endpoint *, const atbus::connection *,
                                              const atbus::message *m) {
  // call failed callback if it's message transfer
  if (nullptr == m) {
    FWLOGERROR("app {:#x} receive a send failure without message", get_app_id());
    return EN_ATAPP_ERR_SEND_FAILED;
  }

  const auto *head = m->get_head();
  if (nullptr == head) {
    FWLOGERROR("app {:#x} receive a message without message head", get_app_id());
    return EN_ATBUS_ERR_BAD_DATA;
  }
  auto body_type = m->get_body_type();
  if (head->result_code() < 0) {
    FWLOGERROR("app {:#x} receive a send failure from {:#x}, message cmd: {}, type: {}, ret: {}, sequence: {}",
               get_app_id(), head->source_bus_id(), atbus::message_handler::get_body_name(body_type), head->type(),
               head->result_code(), head->sequence());
  }

  if (atbus::message_body_type::kDataTransformRsp != body_type || 0 == head->source_bus_id()) {
    FWLOGERROR("receive a message from unknown source {} or invalid body case", head->source_bus_id());
    return EN_ATBUS_ERR_BAD_DATA;
  }

  const auto &transform_rsp = m->body().data_transform_rsp();
  if (atbus_connector_) {
    atbus_connector_->on_receive_forward_response(
        head->source_bus_id(), transform_rsp.from(), head->type(), head->sequence(), head->result_code(),
        gsl::span<const unsigned char>(reinterpret_cast<const unsigned char *>(transform_rsp.content().c_str()),
                                       transform_rsp.content().size()),
        nullptr);
    return 0;
  }

  app_id_t from_id = transform_rsp.from();
  app::message_t message;
  message.data = gsl::span<const unsigned char>(
      reinterpret_cast<const unsigned char *>(transform_rsp.content().c_str()), transform_rsp.content().size());
  message.metadata = nullptr;
  message.message_sequence = head->sequence();
  message.type = head->type();

  app::message_sender_t sender;
  sender.direct_source_id = head->source_bus_id();
  sender.id = from_id;
  sender.remote = get_endpoint(from_id);
  if (nullptr != sender.remote) {
    sender.name = sender.remote->get_name();
    if (atapp_endpoint::internal_accessor::is_replaced(*sender.remote)) {
      atapp_endpoint::internal_accessor::defer_replaced_endpoint(*sender.remote);
    }
  }

  trigger_event_on_forward_response(sender, message, head->result_code());
  return 0;
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
int app::bus_evt_callback_on_error(const atbus::node &n, const atbus::endpoint *ep, const atbus::connection *conn,
                                   int status, ATBUS_ERROR_TYPE errcode) {
  // meet eof or reset by peer is not a error
  if (UV_EOF == status || UV_ECONNRESET == status) {
    const char *msg = UV_EOF == status ? "got EOF" : "reset by peer";
    if (nullptr != conn) {
      if (nullptr != ep) {
        FWLOGINFO("bus node {:#x} endpoint {:#x} connection {}({}) closed: {}", n.get_id(), ep->get_id(),
                  reinterpret_cast<const void *>(conn), conn->get_address().address, msg);
      } else {
        FWLOGINFO("bus node {:#x} connection {}({}) closed: {}", n.get_id(), reinterpret_cast<const void *>(conn),
                  conn->get_address().address, msg);
      }

    } else {
      if (nullptr != ep) {
        FWLOGINFO("bus node {:#x} endpoint {:#x} closed: {}", n.get_id(), ep->get_id(), msg);
      } else {
        FWLOGINFO("bus node {:#x} closed: {}", n.get_id(), msg);
      }
    }
    return 0;
  }

  if (nullptr != conn) {
    if (nullptr != ep) {
      FWLOGERROR("bus node {:#x} endpoint {:#x} connection {}({}) error, status: {}, error code: {}", n.get_id(),
                 ep->get_id(), reinterpret_cast<const void *>(conn), conn->get_address().address, status, errcode);
    } else {
      FWLOGERROR("bus node {:#x} connection {}({}) error, status: {}, error code: {}", n.get_id(),
                 reinterpret_cast<const void *>(conn), conn->get_address().address, status, errcode);
    }

  } else {
    if (nullptr != ep) {
      FWLOGERROR("bus node {:#x} endpoint {:#x} error, status: {}, error code: {}", n.get_id(), ep->get_id(), status,
                 errcode);
    } else {
      FWLOGERROR("bus node {:#x} error, status: {}, error code: {}", n.get_id(), status, errcode);
    }
  }

  return 0;
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
int app::bus_evt_callback_on_info_log(const atbus::node &n, const atbus::endpoint *ep, const atbus::connection *conn,
                                      const char *msg) {
  FWLOGINFO("bus node {:#x} endpoint {:#x}({}) connection {}({}) message: {}", n.get_id(),
            (nullptr == ep ? 0 : ep->get_id()), reinterpret_cast<const void *>(ep),
            reinterpret_cast<const void *>(conn), (nullptr == conn ? "" : conn->get_address().address.c_str()),
            (nullptr == msg ? "" : msg));
  return 0;
}

int app::bus_evt_callback_on_register(const atbus::node &n, const atbus::endpoint *ep, const atbus::connection *conn,
                                      int res) {
  ++stats_.last_proc_event_count;

  if (nullptr != conn) {
    if (nullptr != ep) {
      FWLOGINFO("bus node {:#x} endpoint {:#x} connection {}({}) registered, res: {}", n.get_id(), ep->get_id(),
                reinterpret_cast<const void *>(conn), conn->get_address().address, res);
    } else {
      FWLOGINFO("bus node {:#x} connection {}({}) registered, res: {}", n.get_id(),
                reinterpret_cast<const void *>(conn), conn->get_address().address, res);
    }

  } else {
    if (nullptr != ep) {
      FWLOGINFO("bus node {:#x} endpoint {:#x} registered, res: {}", n.get_id(), ep->get_id(), res);
    } else {
      FWLOGINFO("bus node {:#x} registered, res: {}", n.get_id(), res);
    }
  }

  if (nullptr != ep && atbus_connector_) {
    atbus_connector_->on_register(n, ep, conn, res);
  }

  return 0;
}

int app::bus_evt_callback_on_shutdown(const atbus::node &n, int reason) {
  FWLOGINFO("bus node {:#x} shutdown, reason: {}", n.get_id(), reason);
  return stop();
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
int app::bus_evt_callback_on_available(const atbus::node &n, int res) {
  FWLOGINFO("bus node {:#x} initialze done, res: {}", n.get_id(), res);
  return res;
}

int app::bus_evt_callback_on_invalid_connection(const atbus::node &n, const atbus::connection *conn, int res) {
  ++stats_.last_proc_event_count;

  if (nullptr == conn) {
    FWLOGERROR("bus node {:#x} recv a invalid nullptr connection , res: {}", n.get_id(), res);
  } else {
    // already disconncted finished.
    if (atbus::connection::state_t::kDisconnected != conn->get_status()) {
      if (is_closing()) {
        FWLOGINFO(
            "bus node {:#x} make a invalid connection {}({}) when closing, all unfinished connection will be aborted. "
            "res: {}",
            n.get_id(), reinterpret_cast<const void *>(conn), conn->get_address().address, res);
      } else {
        if (conn->check_flag(atbus::connection::flag_t::kTemporary)) {
          FWLOGWARNING("bus node {:#x} temporary connection {}({}) expired. res: {}", n.get_id(),
                       reinterpret_cast<const void *>(conn), conn->get_address().address, res);
        } else {
          FWLOGERROR("bus node {:#x} make a invalid connection {}({}). res: {}", n.get_id(),
                     reinterpret_cast<const void *>(conn), conn->get_address().address, res);
        }
      }
    }
  }

  if (atbus_connector_) {
    atbus_connector_->on_invalid_connection(n, conn, res);
  }

  return 0;
}

int app::bus_evt_callback_on_custom_command_request(const atbus::node &n, const atbus::endpoint *,
                                                    const atbus::connection *, app_id_t /*src_id*/,
                                                    gsl::span<gsl::span<const unsigned char>> args,
                                                    std::list<std::string> &rsp) {
  ++stats_.last_proc_event_count;
  ++stats_.receive_custom_command_request_count;
  if (args.empty()) {
    return 0;
  }

  std::vector<std::string> args_str;
  std::stringstream ss_log;
  args_str.resize(args.size());

  for (size_t i = 0; i < args_str.size(); ++i) {
    args_str[i].assign(reinterpret_cast<const char *>(args[i].data()), args[i].size());
    if (args_str[i].size() > 256) {
      ss_log << " ";
      ss_log.write(args_str[i].c_str(), 64);
      ss_log << "...";
      ss_log.write(args_str[i].c_str() + args_str[i].size() - 64, 64);
    } else {
      ss_log << " " << args_str[i];
    }
  }
  FWLOGINFO("app {}({:#x}) receive a command:{}", get_app_name(), get_app_id(), ss_log.str());

  atfw::util::cli::cmd_option_ci::ptr_type cmd_mgr = get_command_manager();
  custom_command_sender_t sender{};
  sender.self = this;
  sender.response = &rsp;
  cmd_mgr->start(args_str, true, &sender);

  size_t max_size = n.get_conf().message_size;
  size_t use_size = 0;
  size_t sum_size = 0;
  bool is_truncated = false;
  constexpr const size_t command_reserve_header = 8;  // 8 bytes for libatbus command header.
  for (std::list<std::string>::iterator iter = rsp.begin(); iter != rsp.end();) {
    std::list<std::string>::iterator cur = iter++;
    sum_size += (*cur).size();
    if (is_truncated) {
      rsp.erase(cur);
      continue;
    }
    if (use_size + cur->size() + command_reserve_header >= max_size) {
      if (use_size + command_reserve_header >= max_size) {
        rsp.erase(cur);
      } else {
        cur->resize(max_size - use_size - command_reserve_header);
      }
      use_size = max_size;
      is_truncated = true;
    } else {
      use_size += (*cur).size() + command_reserve_header;
    }
  }

  if (is_truncated) {
    std::stringstream ss;
    ss << "Response message size " << sum_size << " is greater than size limit " << max_size
       << ", some data will be truncated.";
    rsp.push_back(ss.str());
  }
  return 0;
}

int app::bus_evt_callback_on_new_connection(const atbus::node &n, const atbus::connection *conn) {
  if (nullptr == conn) {
    return 0;
  }

  if (atbus_connector_) {
    atbus_connector_->on_new_connection(n, conn);
  }

  return 0;
}

int app::bus_evt_callback_on_close_connection(const atbus::node &n, const atbus::endpoint *ep,
                                              const atbus::connection *conn) {
  if (nullptr == conn) {
    return 0;
  }

  if (atbus_connector_) {
    atbus_connector_->on_close_connection(n, ep, conn);
  }

  return 0;
}

int app::bus_evt_callback_on_add_endpoint(const atbus::node &n, atbus::endpoint *ep, int res) {
  ++stats_.last_proc_event_count;

  if (nullptr == ep) {
    FWLOGERROR("bus node {:#x} make connection to nullptr, res: {}", n.get_id(), res);
  } else {
    FWLOGINFO("bus node {:#x} make connection to {:#x} done, res: {}", n.get_id(), ep->get_id(), res);
    if (atbus_connector_) {
      atbus_connector_->on_add_endpoint(n, ep, res);
    }

    if (evt_on_app_connected_) {
      evt_on_app_connected_(std::ref(*this), std::ref(*ep), res);
    }
  }
  return 0;
}

int app::bus_evt_callback_on_remove_endpoint(const atbus::node &n, atbus::endpoint *ep, int res) {
  ++stats_.last_proc_event_count;

  if (nullptr == ep) {
    FWLOGERROR("bus node {:#x} release connection to nullptr, res: {}", n.get_id(), res);
  } else {
    FWLOGINFO("bus node {:#x} release connection to {:#x} done, res: {}", n.get_id(), ep->get_id(), res);
    if (atbus_connector_) {
      atbus_connector_->on_remove_endpoint(n, ep, res);
    }

    if (evt_on_app_disconnected_) {
      evt_on_app_disconnected_(std::ref(*this), std::ref(*ep), res);
    }
  }
  return 0;
}

int app::bus_evt_callback_on_custom_command_response(const atbus::node &, const atbus::endpoint *,
                                                     const atbus::connection *, app_id_t src_id,
                                                     gsl::span<gsl::span<const unsigned char>> args, uint64_t /*seq*/) {
  ++stats_.last_proc_event_count;
  ++stats_.receive_custom_command_reponse_count;
  if (args.empty()) {
    return 0;
  }

  atfw::util::cli::shell_stream ss(std::cout);
  for (size_t i = 0; i < args.size(); ++i) {
    std::string text(reinterpret_cast<const char *>(args[i].data()), args[i].size());
    ss() << "Custom Command: (" << LOG_WRAPPER_FWAPI_FORMAT("{:#x}", src_id) << "): " << text << '\n';
  }

  return 0;
}

void app::init_failed_cleanup(size_t inited_mod_idx, size_t init_failed_mod_idx) {
  // Roll back module lifecycle after initialization failure.
  // Strategy:
  // 1) stop already-initialized modules in order (except the failed one in normal pass),
  // 2) respect suspend-stop modules until timeout is reached,
  // 3) disable modules once stop is completed or irrecoverably failed.
  // This keeps shutdown deterministic while still allowing async stop paths to finish.

  // Clamp initialized-module upper bound to the current module container size.
  if (inited_mod_idx > modules_.size()) {
    inited_mod_idx = modules_.size();
  }

  // The failed module may still need explicit stop/disable handling later.
  bool init_failed_need_stop = init_failed_mod_idx < modules_.size() && modules_[init_failed_mod_idx];

  // Try to stop modules that were already initialized before failure.
  // Return true when additional events/time are required to finish stopping.
  auto stop_inited_modules = [this, inited_mod_idx, init_failed_mod_idx]() {
    bool more_event = false;
    for (size_t i = 0; i < inited_mod_idx && i < modules_.size(); ++i) {
      // Skip the failed module here and any invalid/disabled module entry.
      if (i == init_failed_mod_idx || !modules_[i] || !modules_[i]->is_enabled()) {
        continue;
      }

      // Module requests deferred stop; keep event loop running unless timeout fired.
      if (modules_[i]->check_suspend_stop() && !check_flag(flag_t::kTimeout)) {
        more_event = true;
        continue;
      }

      // stop() result convention:
      //   0  => stopped successfully, disable now.
      //   <0 => stop failed permanently, disable and log error.
      //   >0 => stop pending, wait for more events.
      int res = modules_[i]->stop();
      if (0 == res) {
        modules_[i]->disable();
      } else if (res < 0) {
        modules_[i]->disable();
        FWLOGERROR("try to stop module {} after init failed but failed and return {}", modules_[i]->name(), res);
      } else {
        more_event = true;
      }
    }

    return more_event;
  };

  auto run_loop_once_without_module_stop = [this]() {
    atfw::util::time::time_utility::update();
    process_custom_timers();

    ev_loop_t *loop = get_evloop();
    if (nullptr != loop) {
      flag_guard_t in_callback_guard(*this, flag_t::kInCallback);
      uv_run(loop, UV_RUN_ONCE);
    }

    if (0 != pending_signals_[0]) {
      process_signals();
    }
  };

  // Mark app as stopping, but keep failed/uninitialized modules out of normal stop().
  stop();

  while (!check_flag(flag_t::kTimeout)) {
    bool more_event = stop_inited_modules();

    if (init_failed_need_stop) {
      int res = modules_[init_failed_mod_idx]->init_failed_stop();
      if (res <= 0) {
        if (res < 0) {
          FWLOGERROR("try to stop module {} after init failed but failed and return {}",
                     modules_[init_failed_mod_idx]->name(), res);
        }
        init_failed_need_stop = false;
      } else {
        more_event = true;
      }
    }

    if (!more_event) {
      break;
    }

    run_loop_once_without_module_stop();
  }

  if (check_flag(flag_t::kTimeout)) {
    for (size_t i = 0; i < inited_mod_idx && i < modules_.size(); ++i) {
      if (i == init_failed_mod_idx || !modules_[i] || !modules_[i]->is_enabled()) {
        continue;
      }

      FWLOGERROR("try to stop module {} after init failed but timeout", modules_[i]->name());
      modules_[i]->timeout();
      modules_[i]->disable();
    }
  }

  if (init_failed_mod_idx < modules_.size() && modules_[init_failed_mod_idx]) {
    if (init_failed_need_stop && check_flag(flag_t::kTimeout)) {
      modules_[init_failed_mod_idx]->init_failed_timeout();
    }

    modules_[init_failed_mod_idx]->init_failed_cleanup();
  }

  for (size_t cleanup_idx = inited_mod_idx; cleanup_idx > 0; --cleanup_idx) {
    size_t module_idx = cleanup_idx - 1;
    if (module_idx == init_failed_mod_idx) {
      continue;
    }

    if (modules_[module_idx]) {
      modules_[module_idx]->cleanup();
    }
  }

  if (evt_on_all_module_cleaned_) {
    evt_on_all_module_cleaned_(*this);
  }
}

void app::app_evt_on_finally() {
  while (!evt_on_finally_.empty()) {
    callback_fn_on_finally_list_t fns;
    fns.swap(evt_on_finally_);
    for (auto &fn : fns) {
      fn(*this);
    }
  }
}

void app::invoke_connectors(void (atapp_connector_impl::*callback)()) {
  atfw::util::nostd::scoped_lock<std::recursive_mutex> lock{connectors_lock_};
  // 注册只向列表尾部追加。回调中新注册的连接器从下次分发开始参与，无需每帧复制列表。
  auto iter = connectors_.begin();
  for (auto remaining = connectors_.size(); remaining > 0; --remaining, ++iter) {
    (iter->get()->*callback)();
  }
}

LIBATAPP_MACRO_API void app::add_connector_inner(const std::shared_ptr<atapp_connector_impl> &connector) {
  if (!connector || check_flag(flag_t::kDestroying)) {
    return;
  }

  std::lock_guard<std::recursive_mutex> lock_guard{connectors_lock_};

  connectors_.push_back(connector);

  // record all protocols
  for (atapp_connector_impl::protocol_set_t::const_iterator iter = connector->get_support_protocols().begin();
       iter != connector->get_support_protocols().end(); ++iter) {
    connector_protocol_map_t::const_iterator find_iter = connector_protocols_.find(*iter);
    if (find_iter != connector_protocols_.end()) {
      FWLOGWARNING("protocol {} is already registered by {}, we will overwrite it with {}", *iter,
                   find_iter->second->name(), connector->name());
    }

    connector_protocols_[*iter] = connector;
  }
}

void app::setup_command() {
  atfw::util::cli::cmd_option_ci::ptr_type cmd_mgr = get_command_manager();

  // start server
  cmd_mgr->bind_cmd("start", &app::app::command_handler_start, this);
  // stop server
  cmd_mgr->bind_cmd("stop", &app::app::command_handler_stop, this);
  // reload all configures
  cmd_mgr->bind_cmd("reload", &app::app::command_handler_reload, this);
  // enable discovery
  cmd_mgr->bind_cmd("enable-discovery", &app::command_handler_enable_discovery, this)
      ->set_help_msg("enable-discovery                            enable etcd discovery module.");
  // disable discovery
  cmd_mgr->bind_cmd("disable-discovery", &app::command_handler_disable_discovery, this)
      ->set_help_msg("disable-discovery                           disable etcd discovery module.");

  cmd_mgr->bind_cmd("list-discovery", &app::command_handler_list_discovery, this)
      ->set_help_msg("list-discovery [start:0] [end]         list all discovery node.");

  // invalid command
  cmd_mgr->bind_cmd("@OnError", &app::command_handler_invalid, this);
}

int app::send_last_command(ev_loop_t *ev_loop) {
  if (last_command_.empty()) {
    FWLOGERROR("command is empty.");
    return EN_ATAPP_ERR_COMMAND_IS_NULL;
  }

  // step 1. using the fastest way to connect to server
  int use_level = 0;
  atbus::channel::channel_address_t use_addr;

  // 发送指令的节点必须加载和目标节点相同的配置，并且部署在同一机器上。所以scope、namespace、label等都是相同的
  // 这里就不用再根据这些判定一次连接可达性
  for (int i = 0; i < conf_.origin.bus().listen_size(); ++i) {
    atbus::channel::channel_address_t parsed_addr;
    make_address(conf_.origin.bus().listen(i), parsed_addr);
    int parsed_level = 0;
    if (0 == UTIL_STRFUNC_STRNCASE_CMP("shm", parsed_addr.scheme.c_str(), 3)) {
      parsed_level = 6;
    } else if (0 == UTIL_STRFUNC_STRNCASE_CMP("unix", parsed_addr.scheme.c_str(), 4) ||
               0 == UTIL_STRFUNC_STRNCASE_CMP("pipe", parsed_addr.scheme.c_str(), 4)) {
      parsed_level = 5;
    } else if (0 == UTIL_STRFUNC_STRNCASE_CMP("atcp", parsed_addr.scheme.c_str(), 4) ||
               0 == UTIL_STRFUNC_STRNCASE_CMP("ipv6", parsed_addr.scheme.c_str(), 4)) {
      parsed_level = 4;
#ifdef ATBUS_MACRO_AUDP_V1
    } else if (0 == UTIL_STRFUNC_STRNCASE_CMP("audp", parsed_addr.scheme.c_str(), 4)) {
      parsed_level = 3;
#endif
    } else if (0 == UTIL_STRFUNC_STRNCASE_CMP("ipv4", parsed_addr.scheme.c_str(), 4)) {
      parsed_level = 2;
    } else if (0 == UTIL_STRFUNC_STRNCASE_CMP("dns", parsed_addr.scheme.c_str(), 3)) {
      parsed_level = 1;
    }

    if (parsed_level > use_level) {
#ifdef _WIN32
      // Preserve the existing Windows preference for an already selected local stream.
      if (parsed_level == 6 && use_level != 0) {
        continue;
      }
#endif
      use_addr = parsed_addr;
      use_level = parsed_level;
    }
  }

  if (use_level <= 0) {
    FWLOGERROR("there is no available listener address to send command.");
    return EN_ATAPP_ERR_NO_AVAILABLE_ADDRESS;
  }

  if (ev_loop_ == nullptr) {
    ev_loop_ = ev_loop != nullptr ? ev_loop : uv_default_loop();
  }
  conf_.bus_conf.ev_loop = ev_loop_;
  uv_loop_configure(ev_loop_, UV_METRICS_IDLE_TIME);

  if (!bus_node_) {
    bus_node_ = atbus::node::create();
  }

  // command mode , must no concurrence
  if (!bus_node_) {
    FWLOGERROR("create bus node failed");
    return EN_ATAPP_ERR_SETUP_ATBUS;
  }

  // no need to connect to parent node
  conf_.bus_conf.upstream_address.clear();

  // using 0 for command sender
  int ret = bus_node_->init(0, &conf_.bus_conf);
  if (ret < 0) {
    FWLOGERROR("init bus node failed. ret: {}", ret);
    return ret;
  }

  auto close_command_node = gsl::finally([this] {
    bus_node_->reset();
    bus_node_.reset();
  });
  ret = bus_node_->start();
  if (ret < 0) {
    FWLOGERROR("start bus node failed. ret: {}", ret);
    return ret;
  }

  // step 2. connect failed return error code
  FWLOGDEBUG("start to connect to {}", use_addr.address);
  atbus::endpoint *ep = nullptr;
  const bool is_sync_channel = 0 == UTIL_STRFUNC_STRCASE_CMP("shm", use_addr.scheme.c_str());
  atbus::connection::ptr_t command_connection;
  if (is_sync_channel) {
    // preallocate endpoint when using shared memory channel, because this channel can not be connected without endpoint
    atbus::endpoint::ptr_t new_ep =
        atbus::endpoint::create(bus_node_.get(), conf_.id, atbus::node::get_pid(), atbus::node::get_hostname());
    ret = bus_node_->add_endpoint(new_ep);
    if (ret < 0) {
      FWLOGERROR("connect to {} failed. ret: {}", use_addr.address, ret);
      return ret;
    }

    ret = bus_node_->connect(use_addr.address, new_ep.get());
    if (ret >= 0) {
      ep = new_ep.get();
    }
#ifdef ATBUS_MACRO_AUDP_V1
  } else if (0 == UTIL_STRFUNC_STRCASE_CMP("audp", use_addr.scheme.c_str())) {
    atbus::channel::io_stream_udp_connect_options dial;
    dial.expected_bus_id = conf_.id;
    ret = bus_node_->connect_audp(use_addr.address, dial, command_connection);
#endif
  } else {
    ret = bus_node_->connect(use_addr.address);
  }

  if (ret < 0) {
    FWLOGERROR("connect to {} failed. ret: {}", use_addr.address, ret);
    return ret;
  }

  // step 3. setup timeout timer
  bool hold_timeout_timer = setup_timeout_timer(conf_.origin.timer().initialize_timeout());
  auto timeout_timer_guard = gsl::finally([hold_timeout_timer, this]() {
    if (hold_timeout_timer) {
      this->close_timer(this->tick_timer_.timeout_timer);
    }
  });

  if (tick_timer_.timeout_timer == nullptr) {
    return EN_ATAPP_ERR_SETUP_TIMER;
  }

  // step 4. waiting for connect success
  while (nullptr == ep) {
    // If there is no connection timer, it means connecting is arleady failed.
    if (0 == bus_node_->get_connection_timer_size()) {
      break;
    }

    flag_guard_t in_callback_guard(*this, flag_t::kInCallback);
    uv_run(ev_loop_, UV_RUN_ONCE);

    if (check_flag(flag_t::kTimeout)) {
      break;
    }
    ep = command_connection != nullptr ? command_connection->get_binding() : bus_node_->get_endpoint(conf_.id);
  }

  if (nullptr == ep) {
    FWLOGERROR("connect to {} failed or timeout.", use_addr.address);
    return EN_ATAPP_ERR_CONNECT_ATAPP_FAILED;
  }
  FWLOGDEBUG("connect to {} success", use_addr.address);

  flag_guard_t running_guard(*this, flag_t::kRunning);

  // step 5. send data
  std::vector<gsl::span<const unsigned char>> command_args;
  command_args.reserve(last_command_.size());
  for (size_t i = 0; i < last_command_.size(); ++i) {
    command_args.push_back(gsl::span<const unsigned char>(
        reinterpret_cast<const unsigned char *>(last_command_[i].data()), last_command_[i].size()));
  }

  atbus::node::send_data_options_t options;
  bool received = false;
  int command_result = 0;
  bus_node_->set_on_custom_command_response_handle(
      [&](const atbus::node &n, const atbus::endpoint *response_ep, const atbus::connection *conn, atbus::bus_id_t id,
          gsl::span<gsl::span<const unsigned char>> body, uint64_t sequence) {
        if (received || sequence != options.sequence || id != conf_.id ||
            (command_connection != nullptr && command_connection.get() != conn)) {
          return 0;
        }
        received = true;
#ifdef ATBUS_MACRO_AUDP_V1
        if (command_connection != nullptr) {
          command_result = command_connection->get_last_audp_command_result();
        }
#endif
        return bus_evt_callback_on_custom_command_response(n, response_ep, conn, id, body, sequence);
      });
  auto clear_response = gsl::finally([this] {
    if (bus_node_ != nullptr) {
      bus_node_->set_on_custom_command_response_handle({});
    }
  });

  FWLOGDEBUG("send command message to {:#x} with address = {}", ep->get_id(), use_addr.address);
#ifdef ATBUS_MACRO_AUDP_V1
  if (command_connection != nullptr) {
    ret = bus_node_->send_custom_command(*command_connection, gsl::make_span(command_args), options);
  } else {
#endif
    ret = bus_node_->send_custom_command(ep->get_id(), gsl::make_span(command_args), options);
#ifdef ATBUS_MACRO_AUDP_V1
  }
#endif
  if (ret < 0) {
    FWLOGERROR("send command failed. ret: {}", ret);
    return ret;
  }

  // step 6. waiting for send done(for shm, no need to wait, for io_stream fd, waiting write callback)
  if (!is_sync_channel) {
    while (!received && !check_flag(flag_t::kTimeout)) {
      ep = bus_node_->get_endpoint(conf_.id);
      if (ep == nullptr || bus_node_->get_self_endpoint() == nullptr ||
          bus_node_->get_self_endpoint()->get_data_connection(ep) == nullptr ||
          (command_connection != nullptr && !command_connection->is_connected())) {
        break;
      }
      flag_guard_t in_callback_guard(*this, flag_t::kInCallback);
      uv_run(ev_loop_, UV_RUN_ONCE);
    }
    ret = received ? command_result : EN_ATAPP_ERR_CONNECT_ATAPP_FAILED;
#ifdef ATBUS_MACRO_AUDP_V1
    // Let final ACKs leave under the same command deadline.
    while (received && command_connection != nullptr && command_connection->has_pending_audp_send() &&
           !check_flag(flag_t::kTimeout)) {
      flag_guard_t in_callback_guard(*this, flag_t::kInCallback);
      uv_run(ev_loop_, UV_RUN_ONCE);
    }
#endif
  }

  command_connection.reset();
  return ret;
}
LIBATAPP_MACRO_NAMESPACE_END
