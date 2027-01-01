// Copyright 2026 atframework
// Test D: Topology change and lost topology tests
//
// Topology: node1(0x401) --proxy--> old_upstream(0x402) <--proxy-- target(0x404)
// For D.1-D.4: old_upstream(0x402) goes offline, new_upstream(0x403) takes over on :21902
// For D.5-D.9: simpler topology variations

#include <atframe/atapp.h>
#include <atframe/connectors/atapp_connector_atbus.h>
#include <atframe/modules/etcd_module.h>
#include <atframe/modules/service_discovery_module.h>
#include <detail/libatbus_error.h>

#include <common/file_system.h>
#include <log/log_wrapper.h>

#include <gsl/util>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "./atapp_test_access.h"
#include "frame/test_macros.h"

#if !defined(NDEBUG)
LIBATAPP_MACRO_NAMESPACE_BEGIN
// Advance only the patrol clock. GC and physical cooldowns keep their own deadlines.
struct endpoint_check_test {
  static std::chrono::steady_clock::duration interval(const app &owner) { return owner.endpoint_check_.interval; }

  static void advance(app &owner, std::chrono::minutes elapsed = std::chrono::minutes::zero()) {
    owner.endpoint_check_.next -= elapsed.count() == 0 ? interval(owner) : elapsed;
    owner.tick();
  }

  static void finish(app &owner) {
    auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (owner.endpoint_check_.next <= std::chrono::steady_clock::now() && std::chrono::steady_clock::now() < limit) {
      owner.tick();
    }
    CASE_EXPECT_TRUE(owner.endpoint_check_.next > std::chrono::steady_clock::now());
  }

  static void round(app &owner) {
    advance(owner);
    finish(owner);
  }

  static void lose_wakers(app &owner) { owner.endpoint_waker_.clear(); }
  static uint64_t next_id(app &owner) { return owner.endpoint_check_.id; }
  static size_t wakers(app &owner) { return owner.endpoint_waker_.size(); }
  static bool wakes_next_tick(app &owner) {
    return !owner.endpoint_waker_.empty() && owner.endpoint_waker_.begin()->first.first <= owner.get_next_tick_time();
  }
  static size_t endpoints(app &owner) { return owner.endpoint_index_by_id_.size(); }
  static app::endpoint_index_by_id_t &by_id(app &owner) { return owner.endpoint_index_by_id_; }
};
LIBATAPP_MACRO_NAMESPACE_END
#endif

namespace {

#if !defined(NDEBUG)

struct topo_test_context {
  int received_message_count = 0;
  int forward_response_count = 0;
  int32_t last_forward_response_error = 0;
  std::vector<std::string> received_messages;
  std::vector<atframework::atapp::app_id_t> received_direct_source_ids;
};

static topo_test_context g_topo_test_ctx;

static void reset_topo_test_context() {
  g_topo_test_ctx.received_message_count = 0;
  g_topo_test_ctx.forward_response_count = 0;
  g_topo_test_ctx.last_forward_response_error = 0;
  g_topo_test_ctx.received_messages.clear();
  g_topo_test_ctx.received_direct_source_ids.clear();
}

static std::string get_topo_test_conf_path(const char *filename) {
  std::string conf_path_base;
  atfw::util::file_system::dirname(__FILE__, 0, conf_path_base);
  return conf_path_base + "/" + filename;
}

static bool check_topo_and_skip_if_missing(const std::string &path) {
  if (!atfw::util::file_system::is_exist(path.c_str())) {
    CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << path << " not found, skip this test" << '\n';
    return true;
  }
  return false;
}

// Helper: pump multiple apps until condition or timeout
template <typename... Apps>
static void pump_apps_until(const std::function<bool()> &cond, std::chrono::seconds timeout, Apps &...apps) {
  auto start = atfw::util::time::time_utility::sys_now();
  auto end = start + timeout;
  while (!cond() && atfw::util::time::time_utility::sys_now() < end) {
    // Expand parameter pack to call run_noblock() on each app
    int dummy[] = {(apps.run_noblock(), 0)...};
    (void)dummy;
    CASE_THREAD_SLEEP_MS(1);
    atfw::util::time::time_utility::update();
  }
}

// Helper: set forward_request callback on target to collect received messages
static void setup_receive_callback(atframework::atapp::app &target, const char *label) {
  target.set_evt_on_forward_request([label](atframework::atapp::app &,
                                            const atframework::atapp::app::message_sender_t &sender,
                                            const atframework::atapp::app::message_t &msg) {
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_topo_test_ctx.received_messages.emplace_back(received.data(), received.size());
    g_topo_test_ctx.received_direct_source_ids.push_back(sender.direct_source_id);
    ++g_topo_test_ctx.received_message_count;
    CASE_MSG_INFO() << label << ": received: " << received << ", direct_source=0x" << std::hex
                    << sender.direct_source_id << std::dec << '\n';
    return 0;
  });
}

// Helper: set forward_response callback on sender
static void setup_forward_response_callback(atframework::atapp::app &sender, const char *label) {
  sender.set_evt_on_forward_response([label](atframework::atapp::app &,
                                             const atframework::atapp::app::message_sender_t &,
                                             const atframework::atapp::app::message_t &, int32_t error_code) {
    g_topo_test_ctx.last_forward_response_error = error_code;
    ++g_topo_test_ctx.forward_response_count;
    CASE_MSG_INFO() << label << ": forward response error_code=" << error_code << '\n';
    return 0;
  });
}

// Helper: send a message and return the gsl::span used
static int send_test_message(atframework::atapp::app &from, atframework::atapp::app_id_t to, const char *data) {
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(data),
                                          static_cast<size_t>(strlen(data))};
  uint64_t seq = 0;
  return from.send_message(to, 100, msg_span, &seq);
}

// Set up 3-node topology:
//   node1(0x401) --proxy--> old_upstream(0x402) <--proxy-- target(0x404)
static void setup_3node_topology(atframework::atapp::app &node1, atframework::atapp::app &old_upstream,
                                 atframework::atapp::app &target) {
  atapp::test_access::put_siblings(old_upstream, node1, target);
}

// Inject all discovery for 3 apps
static void inject_3node_discovery(atframework::atapp::app &node1, atframework::atapp::app &old_upstream,
                                   atframework::atapp::app &target,
                                   atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> &node1_disc,
                                   atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> &upstream_disc,
                                   atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> &target_disc) {
  node1_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  upstream_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  target_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();

  {
    atapp::protocol::atapp_discovery info;
    node1.pack(info);
    node1_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    old_upstream.pack(info);
    upstream_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    target.pack(info);
    target_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }

  atframework::atapp::app *apps[] = {&node1, &old_upstream, &target};
  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> discs[] = {node1_disc, upstream_disc, target_disc};
  for (auto *app : apps) {
    for (auto &disc : discs) {
      app->get_service_discovery_module()->get_global_discovery().add_node(disc);
    }
  }
}

// Create endpoints for 3 apps
static void create_3node_endpoints(atframework::atapp::app &node1, atframework::atapp::app &old_upstream,
                                   atframework::atapp::app &target,
                                   const atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> &node1_disc,
                                   const atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> &upstream_disc,
                                   const atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> &target_disc) {
  CASE_EXPECT_TRUE(node1.mutable_endpoint(upstream_disc));
  CASE_EXPECT_TRUE(node1.mutable_endpoint(target_disc));
  CASE_EXPECT_TRUE(old_upstream.mutable_endpoint(node1_disc));
  CASE_EXPECT_TRUE(old_upstream.mutable_endpoint(target_disc));
  CASE_EXPECT_TRUE(target.mutable_endpoint(node1_disc));
  CASE_EXPECT_TRUE(target.mutable_endpoint(upstream_disc));
}

static atapp::etcd_discovery_node::ptr_t make_downstream_discovery(atapp::app_id_t id, const char *name = nullptr) {
  atapp::protocol::atapp_discovery info;
  info.set_id(id);
  info.set_name(name != nullptr ? name : "downstream-" + std::to_string(id));
  info.add_listen("ipv4://127.0.0.1:2191" + std::to_string(id));
  auto discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  return discovery;
}

static void put_topology_peer(atapp::app &root, atapp::app_id_t id, atapp::app_id_t parent) {
  atapp::test_access::put_topology_peer(root, id, parent);
}

static void delete_topology_peer(atapp::app &root, atapp::app_id_t id) {
  atapp::test_access::delete_topology_peer(root, id);
}

// Simulate a missed connector notification. The watcher still updates both discovery and the bus registry.
static void put_before_connector_notification(atapp::app &root, atapp::app_id_t id, atapp::app_id_t parent) {
  auto connector = root.get_atbus_connector();
  auto restore = gsl::finally([&] { atapp::test_access::set_atbus_connector(root, connector); });
  atapp::test_access::set_atbus_connector(root, nullptr);
  put_topology_peer(root, id, parent);
}

static void advance_route(atapp::app &root) {
  atapp::test_access::set_sys_now((std::max)(root.get_next_tick_time(), atapp::app::get_sys_now()) +
                                  std::chrono::milliseconds(1));
  root.tick();
}

static void finish_staggered_routes(atapp::app &root) {
  // The first slot was checked separately. Drive the remaining slots at their scheduled ticks so that
  // the per-tick processing budget does not have to cover all 64 endpoints at the two-second checkpoint.
  const auto first = root.get_last_tick_time();
  for (int slot = 1; slot < 16; ++slot) {
    atapp::test_access::set_sys_now(first + root.get_configure_timer_interval() * slot);
    root.tick();
  }
  atapp::test_access::set_sys_now(first + std::chrono::seconds(2));
  root.tick();
}

static bool init_passive_root(atapp::app &root, bool allow_direct = false) {
  const auto conf = get_topo_test_conf_path(allow_direct ? "atapp_test_direct_3.yaml" : "atapp_test_topo_2.yaml");
  const char *args[] = {"root", "-c", conf.c_str(), "start"};
  return root.init(nullptr, 4, args, nullptr) == 0;
}

// These cases measure the configured patrol interval. The topology fixture's one-hour handshake overrides it.
static bool init_patrol_root(atapp::app &root) {
  const auto conf = get_topo_test_conf_path("atapp_test_1.yaml");
  const char *args[] = {"root", "-c", conf.c_str(), "start"};
  return root.init(nullptr, 4, args, nullptr) == 0;
}

static int set_variable(const char *key, const std::string &value) {
#  if defined(_WIN32)
  return _putenv_s(key, value.c_str());
#  else
  return value.empty() ? unsetenv(key) : setenv(key, value.c_str(), 1);
#  endif
}

static void reload_with_idle_proxy_timeout(atapp::app &root, const char *value) {
  const char *key = "ATAPP_BUS_IDLE_PROXY_TIMEOUT";
  const auto previous = atfw::util::file_system::getenv(key);
  auto restore = gsl::finally([&] { set_variable(key, previous); });
  CASE_EXPECT_EQ(0, set_variable(key, value));
  CASE_EXPECT_EQ(0, root.reload());
}

struct counting_atbus_connector : atapp::atapp_connector_atbus {
  using atapp_connector_atbus::atapp_connector_atbus;
  std::vector<size_t> notifications;
  std::vector<std::string> sent;

  void on_pending_messages_changed(atapp::atapp_endpoint &endpoint) override {
    notifications.push_back(endpoint.get_pending_message_count());
    atapp_connector_atbus::on_pending_messages_changed(endpoint);
  }

  int32_t on_send_forward_request(atapp::atapp_connection_handle *, int32_t, uint64_t *,
                                  gsl::span<const unsigned char> data,
                                  const atapp::protocol::atapp_metadata *) override {
    sent.emplace_back(reinterpret_cast<const char *>(data.data()), data.size());
    return 0;
  }
};

static atapp::atapp_endpoint::ptr_t setup_counting_endpoint(atapp::app &root,
                                                            std::shared_ptr<counting_atbus_connector> &bus) {
  if (!init_passive_root(root)) return nullptr;
  bus = root.add_connector<counting_atbus_connector>();
  atapp::test_access::set_atbus_connector(root, bus);
  put_topology_peer(root, 4, root.get_app_id());
  return root.mutable_endpoint(make_downstream_discovery(4));
}

static atapp::atapp_endpoint::ptr_t make_handleless_endpoint(atapp::app &root, uint64_t id,
                                                             const char *name = nullptr) {
  atapp::protocol::atapp_discovery info;
  info.set_id(id);
  info.set_name(name != nullptr ? name : "idle-" + std::to_string(id));
  auto node = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  node->copy_from(info, atapp::etcd_data_version(), 0);
  return root.mutable_endpoint(node);
}

static void check_patrol_callback_mutation(bool rehash) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  for (uint64_t id = 100; id < 104; ++id) {
    make_handleless_endpoint(root, id);
  }
  auto &index = patrol::by_id(root);
  CASE_EXPECT_EQ(4u, index.size());
  if (index.size() != 4) return;
  patrol::lose_wakers(root);
  atapp::test_access::set_sys_now(index.begin()->second->get_gc_timepoint());
  patrol::round(root);
  CASE_EXPECT_EQ(4u, index.size());
  if (index.size() != 4) return;

  // Use the actual iteration order. Neither iterator may survive the callback.
  const auto first = index.begin()->first;
  const auto next = std::next(index.begin())->first;
  using logger = atfw::util::log::log_wrapper;
  auto *sink = logger::mutable_log_cat(logger::categorize_t::DEFAULT);
  CASE_EXPECT_TRUE(sink != nullptr);
  if (!sink) return;
  size_t warnings = 0;
  sink->add_sink([&](const atfw::util::log::log_formatter::caller_info_t &, atfw::util::nostd::string_view text) {
    if (text.find("release leaked endpoint") == atfw::util::nostd::string_view::npos) return;
    if (++warnings != 1) return;
    CASE_EXPECT_EQ(next, patrol::next_id(root));
    if (rehash) {
      CASE_EXPECT_TRUE(root.get_endpoint(first) != nullptr);
      const auto buckets = index.bucket_count();
      index.rehash(buckets * 2);
      CASE_EXPECT_TRUE(index.bucket_count() > buckets);
    } else {
      root.remove_endpoint(next);
      CASE_EXPECT_EQ(0u, index.count(next));
    }
  });
  auto restore_log = gsl::finally([&]() { sink->pop_sink(); });
  patrol::round(root);
  CASE_EXPECT_EQ(rehash ? 4u : 3u, warnings);
  CASE_EXPECT_EQ(rehash ? 1u : 0u, index.size());
  CASE_EXPECT_EQ(rehash ? 1u : 0u, index.count(first));
}

// Moving 2 invalidates the idle target. There is no business edge from 2 to 3.
static bool setup_passive_proxy_chain(atapp::app &root, bool allow_direct = false) {
  if (!init_passive_root(root, allow_direct)) return false;
  auto bus = root.get_bus_node();
  auto connector = root.get_atbus_connector();
  if (bus == nullptr || connector == nullptr) return false;
  put_topology_peer(root, 2, root.get_app_id());
  put_topology_peer(root, 3, root.get_app_id());
  put_topology_peer(root, 4, 2);
  auto parent = make_downstream_discovery(2);
  if (allow_direct) {
    auto info = parent->get_discovery_info();
    info.set_hostname(atbus::node::get_hostname());
    parent->copy_from(info, atapp::etcd_data_version(), 0);
  }
  root.get_service_discovery_module()->get_global_discovery().add_node(parent);
  if (root.mutable_endpoint(make_downstream_discovery(4)) == nullptr ||
      atapp::test_access::proxy_bus_id(connector, 4) != 2) {
    return false;
  }

  put_topology_peer(root, 2, 3);
  return atapp::test_access::proxy_bus_id(connector, 4) == 2 && atapp::test_access::proxy_bus_id(connector, 2) == 0 &&
         atapp::test_access::handle_info(connector, 4).dirty && !atapp::test_access::has_handle(connector, 3) &&
         root.get_endpoint(2) == nullptr && root.get_endpoint(3) == nullptr && bus->get_endpoint(2) == nullptr &&
         bus->get_endpoint(3) == nullptr;
}

// No demand-driven dial may be submitted for a passive downstream or a missing discovery.
static bool wait_for_passive_proxy(atapp::app &root, atapp::app_id_t proxy_id, atapp::app_id_t enqueue = 0) {
  const auto &connector = root.get_atbus_connector();
  const auto before = atapp::test_access::handle_info(connector, proxy_id);
  CASE_EXPECT_TRUE(before.exists && before.timer_handle.expired());
  atapp::test_access::set_sys_now(atapp::app::get_sys_now() + root.get_configure_message_timeout() / 2);
  root.tick();
  const auto after = atapp::test_access::handle_info(connector, proxy_id);
  CASE_EXPECT_TRUE(after.exists && after.timer_handle.expired());
  CASE_EXPECT_EQ(before.attempts, after.attempts);
  CASE_EXPECT_TRUE(before.reconnect_next_timepoint == after.reconnect_next_timepoint);
  if (enqueue != 0) {
    CASE_EXPECT_EQ(0, send_test_message(root, enqueue, "queued"));
  }
  return after.exists;
}

static void check_suspended_rebind(bool pending) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 4, root.get_app_id());
  auto node = make_downstream_discovery(4);
  auto old = root.mutable_endpoint(node);
  atapp::test_access::set_ready(connector, 4);
  auto *handle = old ? old->get_ready_connection_handle() : nullptr;
  CASE_EXPECT_TRUE(handle != nullptr);
  if (!handle) return;
  atapp::test_access::set_unready(connector, 4);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "old"));
  if (!wait_for_passive_proxy(root, 4)) {
    return;
  }
  CASE_EXPECT_TRUE(old->has_connection_handle() && old->get_pending_message_count() == 1);
  if (!old->has_connection_handle()) return;

  auto target = atapp::atapp_endpoint::create(root);
  target->test_update_discovery(node);
  const unsigned char data[] = "new";
  uint64_t seq = 1;
  if (pending) {
    CASE_EXPECT_EQ(0, target->push_forward_message(100, seq, {data, sizeof(data) - 1}, nullptr));
  }
  target->add_connection_handle(*handle);
  CASE_EXPECT_FALSE(old->has_connection_handle());
  CASE_EXPECT_TRUE(target->has_connection_handle());
  CASE_EXPECT_EQ(1u, old->get_pending_message_count());
  atapp::test_access::set_sys_now(root.get_next_tick_time());
  root.tick();
  if (pending) {
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).timer_handle.expired());
    ++seq;
    CASE_EXPECT_EQ(0, target->push_forward_message(100, seq, {data, sizeof(data) - 1}, nullptr));
    const auto state = atapp::test_access::handle_info(connector, 4);
    CASE_EXPECT_EQ(2u, target->get_pending_message_count());
    CASE_EXPECT_TRUE(state.exists && state.timer_handle.expired());
    CASE_EXPECT_EQ(0u, state.attempts);
  } else {
    CASE_EXPECT_TRUE(target->has_connection_handle());
    atapp::test_access::set_sys_now(target->get_gc_timepoint());
    root.tick();
    CASE_EXPECT_FALSE(target->has_connection_handle());
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 4));
  }
  root.remove_endpoint(target);
}

enum class warning_recovery { topology_ready, topology_unready, retry_ready };

static void check_timer_warning_recovery(warning_recovery recovery) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 4, root.get_app_id());
  auto ep = root.mutable_endpoint(make_downstream_discovery(4));
  CASE_EXPECT_TRUE(ep && ep->has_connection_handle());
  if (!ep || !ep->has_connection_handle()) return;
  atapp::test_access::set_ready(connector, 4);
  delete_topology_peer(root, 4);
  if (recovery != warning_recovery::topology_ready) {
    const auto deadline = atapp::test_access::handle_info(connector, 4).lost_topology_timeout;
    atapp::test_access::set_sys_now(deadline - std::chrono::seconds(1));
    root.tick();
    atapp::test_access::set_unready(connector, 4);
  }
  const auto initial = atapp::test_access::handle_info(connector, 4);
  using logger = atfw::util::log::log_wrapper;
  auto *sink = logger::mutable_log_cat(logger::categorize_t::DEFAULT);
  CASE_EXPECT_TRUE(sink != nullptr);
  if (!sink) return;
  bool recovered = false;
  sink->add_sink([&](const atfw::util::log::log_formatter::caller_info_t &, atfw::util::nostd::string_view text) {
    if (text.find("for lost topology timeout") == atfw::util::nostd::string_view::npos) {
      return;
    }
    recovered = true;
    put_topology_peer(root, 4, root.get_app_id());
    if (recovery == warning_recovery::retry_ready) {
      atapp::test_access::set_ready(connector, 4);
    }
  });
  auto restore_log = gsl::finally([&]() { sink->pop_sink(); });
  CASE_EXPECT_FALSE(initial.timer_handle.expired());
  atapp::test_access::set_sys_now(initial.lost_topology_timeout);
  root.tick();
  CASE_EXPECT_TRUE(recovered);
  CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(connector, 4));
  if (recovery == warning_recovery::topology_unready) {
    const auto state = atapp::test_access::handle_info(connector, 4);
    CASE_EXPECT_TRUE(state.exists && state.timer_handle.expired() && state.dirty);
    CASE_EXPECT_TRUE(state.reconnect_next_timepoint == initial.reconnect_next_timepoint);
    CASE_EXPECT_EQ(initial.reconnect_retry_times, state.reconnect_retry_times);
    return;
  }
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
  CASE_EXPECT_TRUE(ep->get_ready_connection_handle() != nullptr);
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).timer_handle.expired());
}

static bool setup_suspended_proxy(atapp::app &root) {
  if (!setup_passive_proxy_chain(root) || !root.mutable_endpoint(make_downstream_discovery(3))) return false;
  auto connector = root.get_atbus_connector();
  root.tick();
  atapp::test_access::set_unready(connector, 3);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "keep proxy"));
  CASE_EXPECT_EQ(0, send_test_message(root, 3, "local"));
  if (!wait_for_passive_proxy(root, 3)) {
    return false;
  }
  root.remove_endpoint(3);
  return root.get_endpoint(3) == nullptr && atapp::test_access::handle_info(connector, 3).proxy_for_count == 1;
}

static void check_suspended_proxy_route(bool route_via_middle, bool connect_before_put = false) {
  atapp::app root, middle;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;
  auto connector = root.get_atbus_connector();
  auto bus = root.get_bus_node();
  put_topology_peer(root, 5, 3);
  auto sibling = root.mutable_endpoint(make_downstream_discovery(5));
  CASE_EXPECT_TRUE(sibling != nullptr);
  if (sibling == nullptr) return;

  // Connect 2 directly while the connector still holds 4 -> 2 -> 3 and 5 -> 3.
  if (connect_before_put) CASE_EXPECT_EQ(0, send_test_message(root, 4, "pending"));
  const auto conf = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  const char *args[] = {"middle", "-c", conf.c_str(), "-id", "2", "start"};
  const auto result = middle.init(nullptr, 6, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) return;
  auto connected = [&]() {
    return bus->is_endpoint_available(2) && middle.get_bus_node()->is_endpoint_available(root.get_app_id());
  };
  pump_apps_until(connected, std::chrono::seconds(8), root, middle);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;

  // Bus topology can change before the connector is notified. A direct connection to 2
  // only serves 4 if the bus also routes 4 through 2.
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 4));
  if (connect_before_put) {
    auto *target = root.get_endpoint(4);
    CASE_EXPECT_TRUE(target != nullptr);
    if (!target) return;
    CASE_EXPECT_EQ(1u, target->get_pending_message_count());
    put_topology_peer(root, 5, 2);
    CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 5));
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 5).dirty);
    CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 5));
    // The parent was already connected. Only its PUT makes the route to 4 usable.
    put_topology_peer(root, 2, root.get_app_id());
    advance_route(root);
    CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 5));
    CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
    CASE_EXPECT_TRUE(target->get_ready_connection_handle() != nullptr);
    return;
  }
  if (route_via_middle) {
    put_topology_peer(root, 2, root.get_app_id());
  }
  put_topology_peer(root, 6, 2);
  auto other = root.mutable_endpoint(make_downstream_discovery(6));
  CASE_EXPECT_TRUE(other != nullptr);
  if (other == nullptr) return;
  CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(0u, atapp::test_access::proxy_bus_id(connector, 2));
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 5));
  CASE_EXPECT_EQ(route_via_middle ? 2u : 3u, atapp::test_access::proxy_bus_id(connector, 6));

  auto restore_time =
      gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  root.tick();
  atapp::test_access::set_unready(connector, 3);
  for (auto id : {4u, 5u, 6u}) {
    CASE_EXPECT_EQ(0, send_test_message(root, id, "queued"));
  }
  if (!wait_for_passive_proxy(root, 3)) {
    return;
  }
  CASE_EXPECT_TRUE(connected());
  CASE_EXPECT_EQ(route_via_middle, atapp::test_access::is_ready(connector, 4));
  auto *target = root.get_endpoint(4);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) return;
  CASE_EXPECT_EQ(route_via_middle ? 0u : 1u, target->get_pending_message_count());
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "resume"));
  CASE_EXPECT_EQ(route_via_middle ? 0u : 2u, target->get_pending_message_count());
  CASE_EXPECT_EQ(route_via_middle, target->get_ready_connection_handle() != nullptr);
  for (auto id : {2u, 4u, 6u}) {
    CASE_EXPECT_EQ(route_via_middle, atapp::test_access::is_ready(connector, id));
  }
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 3));
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 5));
  CASE_EXPECT_EQ(1u, sibling->get_pending_message_count());
  CASE_EXPECT_EQ(route_via_middle ? 0u : 1u, other->get_pending_message_count());
  const auto upstream = atapp::test_access::handle_info(connector, 3);
  CASE_EXPECT_TRUE(upstream.exists);
  CASE_EXPECT_TRUE(upstream.timer_handle.expired());
  CASE_EXPECT_EQ(0u, upstream.attempts);
  if (route_via_middle) {
    // No alternative physical hop can substitute for the lost connection to 2.
    CASE_EXPECT_EQ(0, bus->disconnect(2));
    for (auto id : {2u, 4u, 6u}) {
      CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, id));
    }
    CASE_EXPECT_EQ(0u, target->get_pending_message_count());
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 3).timer_handle.expired());
  }
}

enum class ancestor_move { ready, suspended, missing_discovery, retry, allow_direct, restored_parent };

static void check_delivery_after_hop_connects(atapp::app &root, atapp::app &middle, atapp::app &leaf,
                                              atapp::app_id_t leaf_upstream, const std::vector<std::string> &expected,
                                              int expected_errors);

static void check_queue_after_ancestor_move(ancestor_move scenario, bool proxy_only, atapp::app_id_t leaf_upstream = 2,
                                            bool delayed_hop = false) {
  const bool suspended = scenario == ancestor_move::suspended;
  const bool retry = scenario == ancestor_move::retry;
  const bool allow_direct = scenario == ancestor_move::allow_direct;
  reset_topo_test_context();
  atapp::app root, old, middle, leaf;
  auto restore = gsl::finally([&]() {
    leaf.set_evt_on_forward_request(nullptr);
    root.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
    reset_topo_test_context();
  });
  const bool initialized = setup_passive_proxy_chain(root, allow_direct);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  auto bus = root.get_bus_node();
  setup_forward_response_callback(root, "root");
  // The handle chain 4 -> 2 -> 3 skips 7 and optionally 8. Only 7 will receive the move to 5.
  put_topology_peer(root, 7, 3);
  put_topology_peer(root, 2, 7);
  if (leaf_upstream != 2) {
    put_topology_peer(root, leaf_upstream, 2);
    put_topology_peer(root, 4, leaf_upstream);
  }
  if (!delayed_hop) put_topology_peer(root, 5, root.get_app_id());
  if (!proxy_only) {
    auto parent = root.mutable_endpoint(root.get_discovery_node_by_id(2));
    CASE_EXPECT_TRUE(parent && parent->has_connection_handle());
  } else if (scenario == ancestor_move::missing_discovery) {
    auto discovery = root.get_discovery_node_by_id(2);
    CASE_EXPECT_TRUE(discovery != nullptr);
    root.get_service_discovery_module()->get_global_discovery().remove_node(2);
    root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kDelete, discovery);
    CASE_EXPECT_TRUE(root.get_discovery_node_by_id(2) == nullptr);
  }
  // Establish the old physical binding after the complete topology is present.
  root.remove_endpoint(4);
  auto target = root.mutable_endpoint(make_downstream_discovery(4));
  CASE_EXPECT_TRUE(target && target->has_connection_handle());
  if (!target) {
    return;
  }
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
  std::vector<std::string> expected;
  if (retry) {
    expected.emplace_back("first");
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  }
  if (suspended || retry) {
    expected.emplace_back("old");
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "old"));
  }
  if (suspended) {
    if (!wait_for_passive_proxy(root, 3)) {
      return;
    }
  } else {
    const auto conf = get_topo_test_conf_path(allow_direct ? "atapp_test_direct_2.yaml" : "atapp_test_topo_4.yaml");
    const char *args[] = {"old", "-c", conf.c_str(), "-id", "3", "start"};
    const auto result = old.init(nullptr, 6, args, nullptr);
    CASE_EXPECT_EQ(0, result);
    if (result != 0) return;
    // Pump the physical connection only. The retry batch must still be queued at migration.
    auto ready = [&] {
      bus->poll();
      return bus->is_endpoint_available(3) && atapp::test_access::is_ready(connector, 4);
    };
    pump_apps_until(ready, std::chrono::seconds(8), old);
    CASE_EXPECT_TRUE(ready());
    if (!ready()) return;
  }
  CASE_EXPECT_EQ(expected.size(), target->get_pending_message_count());
  const auto previous = atapp::test_access::handle_info(connector, 2);
  put_topology_peer(root, 7, 5);
  const auto invalidated = atapp::test_access::handle_info(connector, 4);
  CASE_EXPECT_TRUE(invalidated.dirty);
  CASE_EXPECT_EQ(3u, invalidated.proxy_bus_id);
  CASE_EXPECT_EQ(proxy_only, root.get_endpoint(2) == nullptr);
  CASE_EXPECT_EQ(!suspended, atapp::test_access::is_ready(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
  if (retry && !delayed_hop) {
    put_topology_peer(root, 6, 5);
    CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(6)) != nullptr);
  }
  const auto before = atapp::test_access::handle_info(connector, 5);
  expected.emplace_back("new");
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "new"));
  advance_route(root);
  CASE_EXPECT_EQ(expected.size(), target->get_pending_message_count());
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
  if (delayed_hop) {
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
    CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 4));
    if (scenario == ancestor_move::restored_parent) {
      delete_topology_peer(root, 2);
      CASE_EXPECT_EQ(!proxy_only, atapp::test_access::has_lost_topology(connector, 2));
    }
    put_topology_peer(root, 5, root.get_app_id());
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
    if (scenario == ancestor_move::restored_parent) {
      put_topology_peer(root, 2, 7);
      CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(connector, 2));
    }
    if (retry) {
      put_topology_peer(root, 5, root.get_app_id());
    }
    advance_route(root);
  }
  const auto proxy = atapp::test_access::handle_info(connector, 5);
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_TRUE(proxy.exists && proxy.timer_handle.expired());
  CASE_EXPECT_EQ(before.proxy_for_count + 1, proxy.proxy_for_count);
  CASE_EXPECT_EQ(before.reconnect_retry_times, proxy.reconnect_retry_times);
  CASE_EXPECT_TRUE(before.reconnect_next_timepoint == proxy.reconnect_next_timepoint);
  CASE_EXPECT_EQ(0u, proxy.attempts);
  // Idle 2 retains its own binding. It does not relay messages for 4.
  CASE_EXPECT_EQ(previous.proxy_bus_id, atapp::test_access::proxy_bus_id(connector, 2));
  CASE_EXPECT_EQ(!proxy_only, atapp::test_access::has_handle(connector, 3));
  check_delivery_after_hop_connects(root, middle, leaf, leaf_upstream, expected, 0);
}

static void check_delivery_after_hop_connects(atapp::app &root, atapp::app &middle, atapp::app &leaf,
                                              atapp::app_id_t leaf_upstream, const std::vector<std::string> &expected,
                                              int expected_errors) {
  auto bus = root.get_bus_node();
  auto connector = root.get_atbus_connector();
  auto *target = root.get_endpoint(4);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) return;
  // Let 5 reach the leaf before connecting it to the root. No further PUT or send wakes the queue.
  const auto middle_conf = get_topo_test_conf_path("atapp_test_discovery_3.yaml");
  const char *middle_args[] = {"middle", "-c", middle_conf.c_str(), "-id", "5", "start"};
  const auto leaf_conf = get_topo_test_conf_path("atapp_test_downstream_1.yaml");
  const char *leaf_args[] = {"leaf", "-c", leaf_conf.c_str(), "-id", "4", "start"};
  const auto mid_result = middle.init(nullptr, 6, middle_args, nullptr);
  const auto leaf_result = leaf.init(nullptr, 6, leaf_args, nullptr);
  CASE_EXPECT_EQ(0, mid_result);
  CASE_EXPECT_EQ(0, leaf_result);
  if (mid_result != 0 || leaf_result != 0) return;
  setup_receive_callback(leaf, "leaf");
  CASE_EXPECT_EQ(0, leaf.get_bus_node()->connect(middle.get_origin_configure().bus().listen(0)));
  auto connected = [&]() {
    return middle.get_bus_node()->is_endpoint_available(4) && leaf.get_bus_node()->is_endpoint_available(5);
  };
  pump_apps_until(connected, std::chrono::seconds(8), middle, leaf);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  for (auto *node : {&middle, &leaf}) {
    put_topology_peer(*node, root.get_app_id(), 0);
    put_topology_peer(*node, 5, root.get_app_id());
    if (root.get_topology_peer(7) != nullptr) {
      put_topology_peer(*node, 7, 5);
      put_topology_peer(*node, 2, 7);
    } else {
      put_topology_peer(*node, 2, 5);
    }
    if (leaf_upstream != 2) {
      put_topology_peer(*node, leaf_upstream, 2);
    }
    put_topology_peer(*node, 4, leaf_upstream);
  }
  CASE_EXPECT_EQ(0, middle.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
  pump_apps_until([&]() { return bus->is_endpoint_available(5); }, std::chrono::seconds(8), root, middle, leaf);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(5));
  advance_route(root);
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
  if (!atapp::test_access::is_ready(connector, 4)) return;
  pump_apps_until([&]() { return g_topo_test_ctx.received_messages.size() >= expected.size(); },
                  std::chrono::seconds(8), root, middle, leaf);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == expected);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids == std::vector<atapp::app_id_t>(expected.size(), 5));
  CASE_EXPECT_EQ(0u, target->get_pending_message_count());
  CASE_EXPECT_EQ(expected_errors, g_topo_test_ctx.forward_response_count);
  // A later send on the same channel must follow the drained batch without replaying any of it.
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "after"));
  pump_apps_until([&]() { return g_topo_test_ctx.received_messages.size() > expected.size(); }, std::chrono::seconds(8),
                  root, middle, leaf);
  auto delivered = expected;
  delivered.emplace_back("after");
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == delivered);
  CASE_EXPECT_EQ(expected_errors, g_topo_test_ctx.forward_response_count);
}

enum class parent_state { connected, disconnected, suspended };

static void check_pending_after_parent_move(parent_state state, bool shared) {
  const bool suspended = state == parent_state::suspended;
  reset_topo_test_context();
  atapp::app root, old, middle, leaf;
  auto restore = gsl::finally([&]() {
    leaf.set_evt_on_forward_request(nullptr);
    root.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
    reset_topo_test_context();
  });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  setup_forward_response_callback(root, "root");
  put_topology_peer(root, 5, root.get_app_id());
  if (suspended) put_topology_peer(root, 3, root.get_app_id());
  put_topology_peer(root, 2, suspended ? 3 : root.get_app_id());
  put_topology_peer(root, 4, 2);
  auto target = root.mutable_endpoint(make_downstream_discovery(4));
  CASE_EXPECT_TRUE(target != nullptr && target->has_connection_handle());
  if (target == nullptr) return;
  CASE_EXPECT_EQ(suspended ? 3u : 2u, atapp::test_access::proxy_bus_id(connector, 4));
  if (suspended) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "queued"));
    if (!wait_for_passive_proxy(root, 3)) {
      return;
    }
  } else {
    if (shared) CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(2)) != nullptr);
    const auto conf = get_topo_test_conf_path("atapp_test_topo_4.yaml");
    const char *args[] = {"old", "-c", conf.c_str(), "-id", "2", "start"};
    const auto result = old.init(nullptr, 6, args, nullptr);
    CASE_EXPECT_EQ(0, result);
    if (result != 0) return;
    auto ready = [&]() {
      return root.get_bus_node()->is_endpoint_available(2) && atapp::test_access::is_ready(connector, 4);
    };
    pump_apps_until(ready, std::chrono::seconds(8), root, old);
    CASE_EXPECT_TRUE(ready());
    if (!ready()) return;
  }

  if (shared) {
    put_topology_peer(root, 6, 5);
    CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(6)) != nullptr);
  }
  const auto before = atapp::test_access::handle_info(connector, 5);
  CASE_EXPECT_EQ(shared, before.exists);
  const auto target_retries = atapp::test_access::retry_times(connector, 4);
  atapp::test_access::set_sys_now(root.get_next_tick_time());
  put_topology_peer(root, 2, 5);
  if (state == parent_state::disconnected) {
    CASE_EXPECT_EQ(0, root.get_bus_node()->disconnect(2));
    CASE_EXPECT_FALSE(root.get_bus_node()->is_endpoint_available(2));
  }
  if (suspended) {
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
    advance_route(root);
  } else {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "queued"));
  }
  CASE_EXPECT_EQ(1u, target->get_pending_message_count());
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 4));
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  const auto after = atapp::test_access::handle_info(connector, 5);
  CASE_EXPECT_TRUE(after.exists);
  CASE_EXPECT_EQ(shared ? 2u : 1u, after.proxy_for_count);
  if (shared) {
    CASE_EXPECT_TRUE(before.timer_handle.expired());
    CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
    CASE_EXPECT_TRUE(before.reconnect_next_timepoint == after.reconnect_next_timepoint);
  }
  if (suspended) {
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).timer_handle.expired());
    CASE_EXPECT_EQ(target_retries, atapp::test_access::retry_times(connector, 4));
    CASE_EXPECT_TRUE(after.timer_handle.expired());
  } else if (state == parent_state::connected) {
    CASE_EXPECT_TRUE(root.get_bus_node()->is_endpoint_available(2));
    if (shared) CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 2));
  }
  check_delivery_after_hop_connects(root, middle, leaf, 2, {"queued"}, 0);
  root.remove_endpoint(4);
  if (shared) root.remove_endpoint(6);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
}

enum class proxy_reuse { rebind, dial_for_child, dial_for_rebound_child, dial_self, resume_chain, move_resumed_chain };

static void check_passive_proxy_reuse(proxy_reuse reuse) {
  atapp::app root, peer;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root, true);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  const bool chain = reuse == proxy_reuse::resume_chain || reuse == proxy_reuse::move_resumed_chain;
  const auto first_proxy = chain ? 2u : 3u;
  put_topology_peer(root, 3, root.get_app_id());
  put_topology_peer(root, 5, root.get_app_id());
  put_topology_peer(root, 2, chain ? root.get_app_id() : 3);
  put_topology_peer(root, 4, 2);
  auto child = make_downstream_discovery(4);
  auto record = child->get_discovery_info();
  record.set_listen(0, "shm://0x4");
  child->copy_from(record, atapp::etcd_data_version(), 0);
  root.get_service_discovery_module()->get_global_discovery().add_node(child);
  auto target = root.mutable_endpoint(child);
  CASE_EXPECT_TRUE(target != nullptr && atapp::test_access::proxy_bus_id(connector, 4) == first_proxy);
  if (target == nullptr || !wait_for_passive_proxy(root, first_proxy, 4)) {
    return;
  }
  put_topology_peer(root, 2, 5);
  CASE_EXPECT_EQ(first_proxy, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
  advance_route(root);
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_EQ(1u, target->get_pending_message_count());
  const auto passive = atapp::test_access::handle_info(connector, 5);
  CASE_EXPECT_TRUE(passive.exists && passive.timer_handle.expired());
  CASE_EXPECT_EQ(0u, passive.reconnect_retry_times);

  if (reuse == proxy_reuse::rebind) {
    // An active sibling already has a pending message and its own backoff before it moves to 5.
    put_topology_peer(root, 7, root.get_app_id());
    put_topology_peer(root, 6, 7);
    auto sibling = root.mutable_endpoint(make_downstream_discovery(6));
    CASE_EXPECT_TRUE(sibling != nullptr);
    if (sibling == nullptr) return;
    CASE_EXPECT_EQ(0, send_test_message(root, 6, "sibling"));
    const auto before = atapp::test_access::handle_info(connector, 6);
    CASE_EXPECT_TRUE(before.timer_handle.expired());
    atapp::test_access::set_sys_now(root.get_next_tick_time());
    put_topology_peer(root, 6, 5);
    CASE_EXPECT_EQ(7u, atapp::test_access::proxy_bus_id(connector, 6));
    advance_route(root);
    const auto after = atapp::test_access::handle_info(connector, 6);
    CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 6));
    CASE_EXPECT_TRUE(after.timer_handle.expired());
    CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
    CASE_EXPECT_TRUE(before.reconnect_next_timepoint == after.reconnect_next_timepoint);
    CASE_EXPECT_EQ(1u, sibling->get_pending_message_count());
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).timer_handle.expired());
    const auto started = atapp::test_access::handle_info(connector, 5);
    CASE_EXPECT_TRUE(started.timer_handle.expired());
    CASE_EXPECT_EQ(2u, started.proxy_for_count);
    CASE_EXPECT_EQ(0u, started.attempts);
    // Resuming 4 later must reuse the timer that 6 just started.
    atapp::test_access::set_sys_now(atapp::app::get_sys_now() + std::chrono::milliseconds(10));
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "resume"));
    const auto shared = atapp::test_access::handle_info(connector, 5);
    CASE_EXPECT_TRUE(shared.timer_handle.expired());
    CASE_EXPECT_TRUE(started.reconnect_next_timepoint == shared.reconnect_next_timepoint);
    CASE_EXPECT_EQ(started.reconnect_retry_times, shared.reconnect_retry_times);
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).timer_handle.expired());
    return;
  }

  // A topology-only hop can become dialable either before or after 4 resumes through 2.
  const auto conf = get_topo_test_conf_path("atapp_test_discovery_3.yaml");
  const char *args[] = {"peer", "-c", conf.c_str(), "-id", "5", "start"};
  const auto result = peer.init(nullptr, 6, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) return;
  auto bus = root.get_bus_node();
  auto &discovery = root.get_service_discovery_module()->get_global_discovery();
  atapp::protocol::atapp_discovery info;
  peer.pack(info);
  auto dial = make_downstream_discovery(5);
  dial->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  discovery.add_node(dial);
  if (reuse == proxy_reuse::move_resumed_chain) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "resume"));
  }
  put_topology_peer(root, 5, 0);
  CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 5).timer_handle.expired());
  if (chain) {
    if (reuse == proxy_reuse::resume_chain) CASE_EXPECT_EQ(0, send_test_message(root, 4, "resume"));
    CASE_EXPECT_EQ(2u, target->get_pending_message_count());
    // After 5 becomes a peer, the missing discovery for 2 blocks 4, regardless of the address of 5.
    advance_route(root);
    CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
    CASE_EXPECT_EQ(0u, atapp::test_access::proxy_bus_id(connector, 2));
    if (!wait_for_passive_proxy(root, 2)) {
      return;
    }
    CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    CASE_EXPECT_TRUE(bus->get_endpoint(5) == nullptr);
  }
  const bool rebind = reuse == proxy_reuse::dial_for_rebound_child;
  const auto waiting = atapp::test_access::handle_info(connector, 5);
  if (reuse != proxy_reuse::dial_self) {
    // A simplex address forces 6 to use 5 for its control connection.
    if (rebind) {
      put_topology_peer(root, 7, root.get_app_id());
    }
    put_topology_peer(root, 6, rebind ? 7 : 5);
    info.Clear();
    info.set_id(6);
    info.set_name("child");
    info.add_listen("shm://0x6");
    dial = make_downstream_discovery(6);
    dial->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    discovery.add_node(dial);
  }
  auto endpoint = root.mutable_endpoint(dial);
  CASE_EXPECT_TRUE(endpoint != nullptr && endpoint->has_connection_handle());
  if (endpoint == nullptr) return;
  if (rebind) {
    CASE_EXPECT_EQ(0, send_test_message(root, 6, "sibling"));
    const auto before = atapp::test_access::handle_info(connector, 6);
    atapp::test_access::set_sys_now(root.get_next_tick_time());
    put_topology_peer(root, 6, 5);
    CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    advance_route(root);
    const auto after = atapp::test_access::handle_info(connector, 6);
    CASE_EXPECT_TRUE(before.timer_handle.expired());
    CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
    CASE_EXPECT_TRUE(before.reconnect_next_timepoint == after.reconnect_next_timepoint);
    CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
    CASE_EXPECT_EQ(1u, endpoint->get_pending_message_count());
    if (bus->get_connection_timer_size() == 0) {
      return;
    }
  }
  if (reuse != proxy_reuse::dial_self) CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 6));
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).timer_handle.expired());
  CASE_EXPECT_TRUE(bus->get_connection_timer_size() != 0 || bus->is_endpoint_available(5));
  if (chain) {
    const auto dialing = atapp::test_access::handle_info(connector, 5);
    CASE_EXPECT_EQ(0u, waiting.attempts);
    CASE_EXPECT_EQ(1u, dialing.attempts);
    CASE_EXPECT_EQ(1u, dialing.proxy_for_count);
  }
  auto connected = [&]() {
    return bus->is_endpoint_available(5) && endpoint->get_ready_connection_handle() != nullptr &&
           peer.get_bus_node()->is_endpoint_available(root.get_app_id()) && bus->get_connection_timer_size() == 0;
  };
  pump_apps_until(connected, std::chrono::seconds(8), root, peer);
  CASE_EXPECT_TRUE(connected());
  if (reuse == proxy_reuse::resume_chain && connected()) {
    // 6 is now idle. 4 is waiting for 2, so only new demand from 6 may start another dial.
    CASE_EXPECT_TRUE(root.get_endpoint(5) == nullptr);
    CASE_EXPECT_EQ(0, peer.get_bus_node()->disconnect(root.get_app_id()));
    CASE_EXPECT_EQ(0, bus->disconnect(5));
    advance_route(root);
    CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    CASE_EXPECT_EQ(2u, target->get_pending_message_count());
    CASE_EXPECT_EQ(0, send_test_message(root, 6, "reconnect"));
    CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
    pump_apps_until(connected, std::chrono::seconds(8), root, peer);
    CASE_EXPECT_TRUE(connected());
  }
}

enum class peer_recovery {
  passive,
  resume,
  disconnect,
  direct,
  missing_discovery,
  delayed_discovery,
  parent_put,
  parent_put_connected,
  parent_put_missing_next,
  parent_put_suspended,
  suspended_missing_next,
  first_send_after_put,
  sibling_send_after_put,
  chain_put,
  chain_repeat_topology,
  chain_resume,
  chain_promote_pending,
  disconnect_pending,
  move_pending,
};

static void check_peer_recovery(peer_recovery scenario) {
  using access = atapp::test_access;
  reset_topo_test_context();
  atapp::app root, peer, leaf;
  auto restore = gsl::finally([&]() {
    leaf.set_evt_on_forward_request(nullptr);
    access::set_sys_now(atfw::util::time::time_utility::sys_now());
    reset_topo_test_context();
  });
  const bool initialized = init_passive_root(root, true);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  const auto conf = get_topo_test_conf_path("atapp_test_discovery_3.yaml");
  const char *args[] = {"peer", "-c", conf.c_str(), "-id", "5", "start"};
  const auto result = peer.init(nullptr, 6, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) return;
  auto bus = root.get_bus_node();
  auto connector = root.get_atbus_connector();
  auto &discovery = root.get_service_discovery_module()->get_global_discovery();
  atapp::protocol::atapp_discovery info;
  peer.pack(info);
  auto proxy = make_downstream_discovery(5);
  proxy->copy_from(info, atapp::etcd_data_version(), 0);
  if (scenario != peer_recovery::delayed_discovery) discovery.add_node(proxy);
  auto add_simplex = [&](atapp::app_id_t id) {
    auto node = make_downstream_discovery(id);
    auto record = node->get_discovery_info();
    record.set_listen(0, "shm://0x" + std::to_string(id));
    node->copy_from(record, atapp::etcd_data_version(), 0);
    discovery.add_node(node);
    return node;
  };
  auto child = add_simplex(4);
  put_topology_peer(root, 5, 0);
  auto accept_peer = [&]() {
    CASE_EXPECT_EQ(0, peer.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
    auto connected = [&]() {
      bus->poll();
      return bus->is_endpoint_available(5) && peer.get_bus_node()->is_endpoint_available(root.get_app_id()) &&
             bus->get_connection_timer_size() == 0;
    };
    // Both apps share the libuv loop. Keep root's retry tick out of the inbound handshake.
    atapp::app::flag_guard_t defer_retry(root, atapp::app::flag_t::kInTick);
    pump_apps_until(connected, std::chrono::seconds(8), peer);
    CASE_EXPECT_TRUE(connected());
  };

  const bool missing = scenario == peer_recovery::missing_discovery;
  const bool chain = scenario == peer_recovery::chain_put || scenario == peer_recovery::chain_repeat_topology ||
                     scenario == peer_recovery::chain_resume || scenario == peer_recovery::chain_promote_pending;
  const bool suspended =
      scenario == peer_recovery::parent_put_suspended || scenario == peer_recovery::suspended_missing_next;
  const bool missing_next =
      scenario == peer_recovery::parent_put_missing_next || scenario == peer_recovery::suspended_missing_next;
  const bool late_send =
      scenario == peer_recovery::first_send_after_put || scenario == peer_recovery::sibling_send_after_put;
  const bool parent_put = scenario == peer_recovery::parent_put || scenario == peer_recovery::parent_put_connected ||
                          suspended || missing_next || late_send || chain;
  const bool connected =
      scenario == peer_recovery::parent_put_connected || scenario == peer_recovery::sibling_send_after_put ||
      scenario == peer_recovery::parent_put_missing_next || (chain && scenario != peer_recovery::chain_promote_pending);
  const bool direct = scenario == peer_recovery::direct;
  const bool disconnect_pending = scenario == peer_recovery::disconnect_pending;
  const bool disconnected = scenario == peer_recovery::disconnect || direct || disconnect_pending;
  const bool move_pending = scenario == peer_recovery::move_pending;
  if (missing || disconnected || connected) {
    accept_peer();
  }
  if (missing || parent_put) {
    if (chain) {
      add_simplex(2);
    }
    if (missing_next || chain) {
      put_topology_peer(root, 7, 5);
    }
    put_topology_peer(root, 2, missing_next || chain ? 7 : 5);
    put_topology_peer(root, 4, 2);
  } else if (move_pending) {
    put_topology_peer(root, 5, root.get_app_id());
    put_topology_peer(root, 4, 5);
  } else if (disconnected && !disconnect_pending) {
    put_topology_peer(root, 4, 5);
  } else {
    put_topology_peer(root, 3, root.get_app_id());
    put_topology_peer(root, 4, 3);
  }
  auto target = root.mutable_endpoint(child);
  CASE_EXPECT_TRUE(target != nullptr);
  if (!target) return;
  if (missing) {
    // 5 already has a data channel, but 2 has not published its discovery yet.
    CASE_EXPECT_EQ(2u, access::proxy_bus_id(connector, 4));
    if (!wait_for_passive_proxy(root, 2, 4)) {
      return;
    }
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "resume"));
    CASE_EXPECT_EQ(2u, access::proxy_bus_id(connector, 4));
    CASE_EXPECT_TRUE(target->get_ready_connection_handle() == nullptr);
    put_topology_peer(root, 4, 2);
    CASE_EXPECT_TRUE(target->get_ready_connection_handle() == nullptr);
    access::set_sys_now(root.get_next_tick_time());
    root.tick();
    CASE_EXPECT_EQ(2u, target->get_pending_message_count());
    CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    return;
  }

  const auto leaf_conf = get_topo_test_conf_path("atapp_test_downstream_1.yaml");
  const char *leaf_args[] = {"leaf", "-c", leaf_conf.c_str(), "-id", "4", "start"};
  const auto leaf_result = leaf.init(nullptr, 6, leaf_args, nullptr);
  CASE_EXPECT_EQ(0, leaf_result);
  if (leaf_result != 0) return;
  setup_receive_callback(leaf, "leaf");
  CASE_EXPECT_EQ(0, leaf.get_bus_node()->connect(peer.get_origin_configure().bus().listen(0)));
  auto linked = [&]() {
    return peer.get_bus_node()->is_endpoint_available(4) && leaf.get_bus_node()->is_endpoint_available(5);
  };
  pump_apps_until(linked, std::chrono::seconds(8), peer, leaf);
  CASE_EXPECT_TRUE(linked());
  if (!linked()) return;
  for (auto *node : {&peer, &leaf}) {
    put_topology_peer(*node, root.get_app_id(), 0);
    put_topology_peer(*node, 5, 0);
    if (missing_next || chain) {
      put_topology_peer(*node, 7, 5);
    }
    if (parent_put) {
      put_topology_peer(*node, 2, missing_next || chain ? 7 : 5);
    }
    put_topology_peer(*node, 4, parent_put ? 2 : 5);
  }
  std::vector<std::string> expected;
  auto promote_parent = [&] {
    // Creating 2's own endpoint replaces 4 -> 7 with 4 -> 2 -> 7. Only 4 has traffic.
    auto parent = root.mutable_endpoint(root.get_discovery_node_by_id(2));
    CASE_EXPECT_TRUE(parent && parent->get_pending_message_count() == 0);
    CASE_EXPECT_EQ(7u, access::proxy_bus_id(connector, 4));
    CASE_EXPECT_EQ(2u, access::handle_info(connector, 7).proxy_for_count);
    CASE_EXPECT_EQ(7u, access::proxy_bus_id(connector, 2));
  };
  if (chain && scenario != peer_recovery::chain_promote_pending) {
    promote_parent();
  }
  if ((parent_put && !late_send) || disconnect_pending || move_pending) {
    if (scenario == peer_recovery::chain_resume) {
      if (!wait_for_passive_proxy(root, 7, 4)) {
        return;
      }
    } else if (suspended) {
      if (!wait_for_passive_proxy(root, 2, 4)) {
        return;
      }
    } else {
      CASE_EXPECT_EQ(0, send_test_message(root, 4, "queued"));
    }
    expected.emplace_back("queued");
    CASE_EXPECT_EQ(1u, target->get_pending_message_count());
    CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
  }
  if (chain) {
    if (scenario == peer_recovery::chain_promote_pending) {
      promote_parent();
    }
    if (scenario == peer_recovery::chain_repeat_topology) {
      put_topology_peer(root, 4, 2);
    }
    if (scenario == peer_recovery::chain_resume) {
      CASE_EXPECT_EQ(0, send_test_message(root, 4, "resume"));
      expected.emplace_back("resume");
    }
    // A repeated topology PUT or a resume must not skip the missing 7 to reach 5.
    CASE_EXPECT_TRUE(root.get_discovery_node_by_id(7) == nullptr);
    CASE_EXPECT_TRUE(target->get_ready_connection_handle() == nullptr);
    // Peer and leaf keep running while root is idle. Never rewind past the preceding PUT.
    access::set_sys_now((std::max)(root.get_next_tick_time(), atapp::app::get_sys_now()));
    root.tick();
    CASE_EXPECT_EQ(expected.size(), target->get_pending_message_count());
    CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    const auto before = access::handle_info(connector, 4);
    CASE_EXPECT_FALSE(before.dirty);
    root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, add_simplex(7));
    CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    CASE_EXPECT_TRUE(access::handle_info(connector, 4).dirty);
    advance_route(root);
    CASE_EXPECT_EQ(connected ? 0u : 1u, bus->get_connection_timer_size());
    if (connected) {
      CASE_EXPECT_TRUE(target->get_ready_connection_handle() != nullptr);
      if (target->get_ready_connection_handle() == nullptr) {
        return;
      }
    } else {
      const auto after = access::handle_info(connector, 4);
      CASE_EXPECT_TRUE(before.timer_handle.expired());
      CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
      CASE_EXPECT_TRUE(before.reconnect_next_timepoint == after.reconnect_next_timepoint);
      if (bus->get_connection_timer_size() == 0) {
        return;
      }
    }
  } else if (parent_put) {
    // Even a connected 5 is ineligible until 2 publishes its simplex-only address.
    CASE_EXPECT_EQ(2u, access::proxy_bus_id(connector, 4));
    CASE_EXPECT_TRUE(target->get_ready_connection_handle() == nullptr);
    const auto before = access::handle_info(connector, 4);
    if (scenario == peer_recovery::parent_put || scenario == peer_recovery::sibling_send_after_put) {
      // Both targets share the missing parent. One may still be idle when its PUT arrives.
      put_topology_peer(root, 6, 2);
      CASE_EXPECT_TRUE(root.mutable_endpoint(add_simplex(6)) != nullptr);
      CASE_EXPECT_EQ(0, send_test_message(root, 6, "sibling"));
      CASE_EXPECT_EQ(2u, access::proxy_bus_id(connector, 6));
      CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    }
    auto parent = add_simplex(2);
    root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, parent);
    CASE_EXPECT_TRUE(access::handle_info(connector, 4).dirty);
    CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    if (suspended && !missing_next) {
      accept_peer();
    }
    if (!late_send || connected) {
      advance_route(root);
    }
    if (late_send) {
      CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
      CASE_EXPECT_EQ(0u, target->get_pending_message_count());
      if (connected) {
        CASE_EXPECT_TRUE(access::is_ready(connector, 6));
      }
      CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
      expected.emplace_back("first");
      if (connected) {
        root.remove_endpoint(6);
      }
    }
    if (missing_next) {
      CASE_EXPECT_EQ(7u, access::proxy_bus_id(connector, 4));
      CASE_EXPECT_TRUE(target->get_ready_connection_handle() == nullptr);
      CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
      root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, add_simplex(7));
      CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
      if (suspended) {
        accept_peer();
      }
      advance_route(root);
    }
    const auto after = access::handle_info(connector, 4);
    CASE_EXPECT_EQ(5u, access::proxy_bus_id(connector, 4));
    CASE_EXPECT_TRUE(bus->get_endpoint(2) == nullptr);
    if (connected) {
      CASE_EXPECT_TRUE(target->get_ready_connection_handle() != nullptr);
      CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    } else if (suspended) {
      CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
      CASE_EXPECT_TRUE(after.timer_handle.expired());
      CASE_EXPECT_TRUE(access::handle_info(connector, 5).timer_handle.expired());
      CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
      CASE_EXPECT_TRUE(target->get_ready_connection_handle() != nullptr);
      CASE_EXPECT_EQ(0u, access::handle_info(connector, 5).attempts);
    } else {
      CASE_EXPECT_TRUE(before.timer_handle.expired());
      CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
      CASE_EXPECT_TRUE(before.reconnect_next_timepoint == after.reconnect_next_timepoint);
      if (!late_send) {
        CASE_EXPECT_EQ(5u, access::proxy_bus_id(connector, 6));
        CASE_EXPECT_EQ(2u, access::handle_info(connector, 5).proxy_for_count);
        root.remove_endpoint(6);
      }
      CASE_EXPECT_FALSE(access::has_handle(connector, 2));
      CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
    }
    if (access::proxy_bus_id(connector, 4) != 5) {
      return;
    }
  } else if (move_pending) {
    put_topology_peer(root, 5, 0);
  } else if (disconnected) {
    // Disconnect the passive peer before the next tick can flush the existing queue.
    if (disconnect_pending) {
      put_topology_peer(root, 4, 5);
      CASE_EXPECT_TRUE(access::handle_info(connector, 4).dirty);
    } else {
      CASE_EXPECT_TRUE(target->get_ready_connection_handle() != nullptr);
    }
    CASE_EXPECT_EQ(0, peer.get_bus_node()->disconnect(root.get_app_id()));
    CASE_EXPECT_EQ(0, bus->disconnect(5));
    if (direct) {
      // A usable address for 4 has arrived since the old connection to 5 was selected.
      info.Clear();
      leaf.pack(info);
      info.set_name(child->get_discovery_info().name());
      child->copy_from(info, atapp::etcd_data_version(), 0);
      root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, child);
    }
  } else {
    if (!wait_for_passive_proxy(root, 3, 4)) {
      return;
    }
    expected.emplace_back("queued");
    put_topology_peer(root, 4, 5);
    if (scenario == peer_recovery::delayed_discovery) {
      discovery.add_node(proxy);
      root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, proxy);
    }
    CASE_EXPECT_TRUE(access::handle_info(connector, 4).timer_handle.expired());
    CASE_EXPECT_TRUE(access::handle_info(connector, 5).timer_handle.expired());
  }
  if (parent_put) {
    CASE_EXPECT_EQ(5u, access::proxy_bus_id(connector, 4));
  }
  if (!parent_put) {
    CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
    if (bus->get_connection_timer_size() != 0) {
      return;
    }
  }
  if (scenario == peer_recovery::passive) {
    accept_peer();
    advance_route(root);
    CASE_EXPECT_EQ(5u, access::proxy_bus_id(connector, 4));
    CASE_EXPECT_EQ(0u, access::handle_info(connector, 5).attempts);
  } else if (!parent_put) {
    const auto before = access::handle_info(connector, 5);
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "new"));
    expected.emplace_back("new");
    advance_route(root);
    CASE_EXPECT_EQ(direct ? 0u : 5u, access::proxy_bus_id(connector, 4));
    CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
    if (bus->get_connection_timer_size() == 0) return;
    const auto started = access::handle_info(connector, 5);
    if (direct) {
      CASE_EXPECT_EQ(0u, access::proxy_bus_id(connector, 4));
      CASE_EXPECT_FALSE(started.exists);
    } else {
      CASE_EXPECT_EQ(before.attempts + 1, started.attempts);
      CASE_EXPECT_TRUE(started.reconnect_next_timepoint > access::handle_info(connector, 4).reconnect_next_timepoint);
    }
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "again"));
    expected.emplace_back("again");
    CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
  }
  pump_apps_until([&]() { return g_topo_test_ctx.received_messages.size() >= expected.size(); },
                  std::chrono::seconds(8), root, peer, leaf);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == expected);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids ==
                   std::vector<atapp::app_id_t>(expected.size(), direct ? root.get_app_id() : 5));
  CASE_EXPECT_EQ(0u, target->get_pending_message_count());
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "after"));
  pump_apps_until([&]() { return g_topo_test_ctx.received_messages.size() > expected.size(); }, std::chrono::seconds(8),
                  root, peer, leaf);
  expected.emplace_back("after");
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == expected);
}

enum class route_update {
  registry_only,
  topology_event,
  topology_with_discovery,
  shared_suspended,
  shared_active,
  revert_before_event,
  move_ancestor,
  move_shared_ancestor,
  sibling_deleted,
  sibling_moved,
  compressed_route,
  compressed_route_deleted,
  compressed_route_pending,
  compressed_route_queued,
  compressed_route_parent_created,
  compressed_route_grandparent_moved,
  move_above_idle_parent,
  move_above_proxy_only_parent,
  move_connected_grandparent,
  move_above_connected_grandparent,
  restore_child_with_descendants,
  ready_intermediate,
  restore_parent_first,
  restore_same_parent,
  rebind_sibling
};

static void check_restored_route(atapp::app &root, atapp::app &middle, atapp::app &leaf, route_update update) {
  auto connector = root.get_atbus_connector();
  const bool parent_first = update == route_update::restore_parent_first;
  put_topology_peer(root, 6, parent_first ? 5 : 3);
  CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(6)) != nullptr);
  if (!parent_first) {
    root.remove_endpoint(4);
    put_topology_peer(root, 4, 5);
    CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(4)) != nullptr);
  }
  auto *target = root.get_endpoint(4);
  CASE_EXPECT_TRUE(target != nullptr);
  CASE_EXPECT_EQ(!parent_first, atapp::test_access::is_ready(connector, 4));
  if (target == nullptr) return;
  root.tick();

  delete_topology_peer(root, 4);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "wait"));
  CASE_EXPECT_EQ(1u, target->get_pending_message_count());
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 4));
  if (parent_first) {
    put_topology_peer(root, 2, 5);
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(connector, 4));
  } else if (update == route_update::rebind_sibling) {
    // A sibling can send through 5 without waking the deleted target.
    atapp::app sibling;
    const auto conf = get_topo_test_conf_path("atapp_test_discovery_3.yaml");
    const char *args[] = {"sibling", "-c", conf.c_str(), "-id", "6", "start"};
    CASE_EXPECT_EQ(0, sibling.init(nullptr, 6, args, nullptr));
    CASE_EXPECT_EQ(0, sibling.get_bus_node()->connect(middle.get_origin_configure().bus().listen(0)));
    pump_apps_until([&] { return middle.get_bus_node()->is_endpoint_available(6); }, std::chrono::seconds(8), middle,
                    sibling);
    put_topology_peer(middle, 6, 5);
    put_topology_peer(sibling, root.get_app_id(), 0);
    put_topology_peer(sibling, 5, root.get_app_id());
    put_topology_peer(sibling, 6, 5);
    int received = 0;
    sibling.set_evt_on_forward_request(
        [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &) {
          CASE_EXPECT_EQ(5u, sender.direct_source_id);
          ++received;
          return 0;
        });
    atapp::test_access::set_unready(connector, 5);
    const auto before = atapp::test_access::handle_info(connector, 5);
    put_topology_peer(root, 6, 5);
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 6).dirty);
    CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 6));
    CASE_EXPECT_EQ(0, send_test_message(root, 6, "check-sibling"));
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 6));
    CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 6));
    pump_apps_until([&] { return received != 0; }, std::chrono::seconds(8), root, middle, sibling);
    CASE_EXPECT_EQ(1, received);
    sibling.set_evt_on_forward_request(nullptr);
    const auto after = atapp::test_access::handle_info(connector, 5);
    CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
    CASE_EXPECT_TRUE(before.reconnect_next_timepoint == after.reconnect_next_timepoint);
  }
  atapp::test_access::set_sys_now(root.get_next_tick_time());
  root.tick();
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 4));
  CASE_EXPECT_EQ(1u, target->get_pending_message_count());
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);

  // No new send or connection event accompanies this PUT.
  put_topology_peer(root, 4, parent_first ? 2 : 5);
  CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(connector, 4));
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
  CASE_EXPECT_EQ(1u, target->get_pending_message_count());
  advance_route(root);
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
  pump_apps_until([]() { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(8), root, middle,
                  leaf);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"wait"}));
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids == std::vector<atapp::app_id_t>({5}));
  CASE_EXPECT_EQ(0u, target->get_pending_message_count());
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
}

static void check_return_to_original_proxy(atapp::app &root, atapp::app &middle, atapp::app &leaf,
                                           route_update update) {
  atapp::app original;
  const bool pending = update == route_update::compressed_route_pending;
  const auto conf = get_topo_test_conf_path(pending ? "atapp_test_discovery_3.yaml" : "atapp_test_topo_4.yaml");
  const char *args[] = {"original", "-c", conf.c_str(), "-id", "2", "start"};
  const auto result = original.init(nullptr, 6, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) return;
  auto bus = root.get_bus_node();
  CASE_EXPECT_EQ(0, leaf.get_bus_node()->connect(original.get_origin_configure().bus().listen(0)));
  auto setup_return_path = [&]() {
    for (auto *node : {&original, &leaf}) {
      put_topology_peer(*node, root.get_app_id(), 0);
      put_topology_peer(*node, 2, root.get_app_id());
      put_topology_peer(*node, 4, 2);
    }
  };
  if (pending) {
    // Only 2 moves. Queue a message before 2 connects to the root, leaving 5 online.
    auto leaf_connected = [&]() { return original.get_bus_node()->is_endpoint_available(4); };
    pump_apps_until(leaf_connected, std::chrono::seconds(8), original, leaf);
    CASE_EXPECT_TRUE(leaf_connected());
    if (!leaf_connected()) return;
    put_topology_peer(root, 2, root.get_app_id());
    auto *target = root.get_endpoint(4);
    CASE_EXPECT_TRUE(target != nullptr && !bus->is_endpoint_available(2));
    if (!target) return;
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "pending"));
    CASE_EXPECT_EQ(1u, target->get_pending_message_count());
    setup_return_path();
    CASE_EXPECT_EQ(0, original.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
  }
  auto connected = [&]() {
    return bus->is_endpoint_available(2) && original.get_bus_node()->is_endpoint_available(4) &&
           leaf.get_bus_node()->is_endpoint_available(2);
  };
  pump_apps_until(connected, std::chrono::seconds(8), root, middle, original, leaf);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;

  auto connector = root.get_atbus_connector();
  if (pending) {
    CASE_EXPECT_TRUE(bus->is_endpoint_available(5));
    advance_route(root);
    CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
    if (!atapp::test_access::is_ready(connector, 4)) return;
    atapp::test_access::set_sys_now(root.get_next_tick_time());
    root.tick();
    pump_apps_until([]() { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(8), root, middle,
                    original, leaf);
    CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"before-move", "pending"}));
    CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids == std::vector<atapp::app_id_t>({5, 2}));
    CASE_EXPECT_TRUE(root.get_endpoint(4) != nullptr && root.get_endpoint(4)->get_pending_message_count() == 0);
    CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
    return;
  }
  const bool deleted = update == route_update::compressed_route_deleted;
  const bool ancestor_only = update == route_update::compressed_route || deleted;
  if (deleted) {
    delete_topology_peer(root, 4);
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(connector, 4));
  }
  const auto deadline = atapp::test_access::handle_info(connector, 4).lost_topology_timeout;
  // If only 2 moved, etcd has no new PUT for 4.
  put_topology_peer(root, 2, root.get_app_id());
  if (update == route_update::compressed_route) {
    // A PUT alone does not replace the still-ready path through 5.
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
    CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  }
  if (!ancestor_only) put_topology_peer(root, 4, 2);
  setup_return_path();
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
  CASE_EXPECT_EQ(0, middle.get_bus_node()->disconnect(root.get_app_id()));
  CASE_EXPECT_EQ(0, bus->disconnect(5));
  if (deleted) {
    // Disconnecting the old physical hop cannot take the place of a PUT for 4.
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(connector, 4));
    CASE_EXPECT_TRUE(deadline == atapp::test_access::handle_info(connector, 4).lost_topology_timeout);
    CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 4));
    put_topology_peer(root, 4, 2);
    CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(connector, 4));
  }
  reset_topo_test_context();
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "after-revert"));
  CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
  pump_apps_until([]() { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(8), root, original,
                  leaf);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"after-revert"}));
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids == std::vector<atapp::app_id_t>({2}));
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
}

static void check_shared_ancestor(atapp::app &root, atapp::app &middle, atapp::app &leaf, route_update update) {
  atapp::app sibling;
  const auto conf = get_topo_test_conf_path("atapp_test_discovery_3.yaml");
  const char *args[] = {"sibling", "-c", conf.c_str(), "-id", "6", "start"};
  const auto result = sibling.init(nullptr, 6, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) return;
  CASE_EXPECT_EQ(0, sibling.get_bus_node()->connect(middle.get_origin_configure().bus().listen(0)));
  auto connected = [&]() {
    return middle.get_bus_node()->is_endpoint_available(6) && sibling.get_bus_node()->is_endpoint_available(5);
  };
  pump_apps_until(connected, std::chrono::seconds(8), root, middle, leaf, sibling);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  put_topology_peer(middle, 6, 5);
  put_topology_peer(sibling, root.get_app_id(), 0);
  put_topology_peer(sibling, 5, root.get_app_id());
  put_topology_peer(sibling, 6, 5);
  int received = 0;
  auto restore = gsl::finally([&]() { sibling.set_evt_on_forward_request(nullptr); });
  sibling.set_evt_on_forward_request(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg) {
        CASE_EXPECT_EQ(5u, sender.direct_source_id);
        CASE_EXPECT_EQ("sibling", std::string(reinterpret_cast<const char *>(msg.data.data()), msg.data.size()));
        ++received;
        return 0;
      });
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 6, root.get_app_id());
  auto other = root.mutable_endpoint(make_downstream_discovery(6));
  CASE_EXPECT_TRUE(other != nullptr);
  if (!other) return;
  put_topology_peer(root, 6, 2);
  root.tick();
  atapp::test_access::set_unready(connector, 3);
  CASE_EXPECT_EQ(0, send_test_message(root, 6, "sibling"));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "old"));
  if (!wait_for_passive_proxy(root, 3)) {
    return;
  }
  CASE_EXPECT_EQ(2u, atapp::test_access::handle_info(connector, 3).proxy_for_count);

  // Move or remove the sibling before notifying the common ancestor so it is outside the changed subtree.
  if (update == route_update::sibling_deleted) {
    delete_topology_peer(root, 6);
  } else if (update == route_update::sibling_moved) {
    put_topology_peer(root, 6, 3);
  }
  put_topology_peer(root, 2, 5);
  const bool reachable = update == route_update::move_shared_ancestor;
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "new"));
  advance_route(root);
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_EQ(reachable, atapp::test_access::is_ready(connector, 6));
  pump_apps_until([]() { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(8), root, middle,
                  leaf, sibling);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"old", "new"}));
  CASE_EXPECT_EQ(reachable ? 0u : 1u, other->get_pending_message_count());
  if (!reachable) {
    CASE_EXPECT_EQ(0, received);
    CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
    put_topology_peer(root, 6, 2);
    atapp::test_access::set_sys_now(root.get_next_tick_time());
    root.tick();
  }
  pump_apps_until([&]() { return received > 0; }, std::chrono::seconds(8), root, middle, leaf, sibling);
  CASE_EXPECT_EQ(1, received);
  CASE_EXPECT_EQ(0u, other->get_pending_message_count());
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
}

static void check_new_proxy_route(route_update update) {
  reset_topo_test_context();
  atapp::app root, middle, leaf;
  auto restore = gsl::finally([&]() {
    leaf.set_evt_on_forward_request(nullptr);
    root.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
    reset_topo_test_context();
  });
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;
  const auto middle_conf = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  const char *middle_args[] = {"middle", "-c", middle_conf.c_str(), "-id", "5", "start"};
  const auto leaf_conf = get_topo_test_conf_path("atapp_test_downstream_1.yaml");
  const char *leaf_args[] = {"leaf", "-c", leaf_conf.c_str(), "-id", "4", "start"};
  const auto mid_result = middle.init(nullptr, 6, middle_args, nullptr);
  const auto leaf_result = leaf.init(nullptr, 6, leaf_args, nullptr);
  CASE_EXPECT_EQ(0, mid_result);
  CASE_EXPECT_EQ(0, leaf_result);
  if (mid_result != 0 || leaf_result != 0) return;
  auto bus = root.get_bus_node();
  CASE_EXPECT_EQ(0, leaf.get_bus_node()->connect(middle.get_origin_configure().bus().listen(0)));
  auto connected = [&]() {
    return bus->is_endpoint_available(5) && middle.get_bus_node()->is_endpoint_available(4) &&
           leaf.get_bus_node()->is_endpoint_available(5);
  };
  pump_apps_until(connected, std::chrono::seconds(8), root, middle, leaf);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  put_topology_peer(root, 5, root.get_app_id());
  for (auto *node : {&middle, &leaf}) {
    put_topology_peer(*node, root.get_app_id(), 0);
    put_topology_peer(*node, 5, root.get_app_id());
    put_topology_peer(*node, 4, 5);
  }
  auto connector = root.get_atbus_connector();
  setup_receive_callback(leaf, "leaf");
  setup_forward_response_callback(root, "root");
  const bool idle_parent =
      update == route_update::move_above_idle_parent || update == route_update::move_above_proxy_only_parent;
  const bool restore_child = update == route_update::restore_child_with_descendants;
  const bool create_parent = update == route_update::compressed_route_parent_created || idle_parent || restore_child;
  const bool move_above_grandparent = update == route_update::move_above_connected_grandparent;
  const bool connect_grandparent = update == route_update::move_connected_grandparent || move_above_grandparent;
  const bool use_grandparent =
      update == route_update::compressed_route_grandparent_moved || connect_grandparent || idle_parent;
  if (update == route_update::compressed_route_queued || create_parent || use_grandparent) {
    // 4 initially routes via 3, skipping 2 and any intermediate ancestors.
    root.remove_endpoint(4);
    if (move_above_grandparent) {
      put_topology_peer(root, 9, 3);
    }
    if (use_grandparent) {
      put_topology_peer(root, 7, move_above_grandparent ? 9 : 3);
      put_topology_peer(root, 2, 7);
    }
    auto target = root.mutable_endpoint(make_downstream_discovery(4));
    CASE_EXPECT_TRUE(target != nullptr);
    if (target == nullptr) return;
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
    CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
    if (restore_child) {
      // 8 keeps 4 in the registry across DELETE. The next PUT must restore 2's downstream list.
      put_topology_peer(root, 8, 4);
      delete_topology_peer(root, 4);
      CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(connector, 4));
      put_topology_peer(root, 4, 2);
      CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(connector, 4));
    }
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "queued"));
    CASE_EXPECT_EQ(1u, target->get_pending_message_count());
    if (create_parent) {
      // Creating the idle parent must not change either child's physical binding.
      put_topology_peer(root, 6, 2);
      auto idle = root.mutable_endpoint(make_downstream_discovery(6));
      CASE_EXPECT_TRUE(idle != nullptr && idle->get_pending_message_count() == 0);
      CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 6));
      auto parent = root.mutable_endpoint(make_downstream_discovery(2));
      CASE_EXPECT_TRUE(parent != nullptr && parent->has_connection_handle());
      if (parent == nullptr) return;
      CASE_EXPECT_EQ(0u, parent->get_pending_message_count());
      CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 2));
      CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
      CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 6));
      CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 2).proxy_for_count);
      CASE_EXPECT_EQ(3u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
      CASE_EXPECT_EQ(1u, target->get_pending_message_count());
      if (update == route_update::move_above_proxy_only_parent) {
        root.remove_endpoint(2);
        CASE_EXPECT_TRUE(root.get_endpoint(2) == nullptr);
        CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
      }
    }
    if (connect_grandparent) {
      // 2 has no handle, so 7 cannot take over 4 when it connects.
      auto ancestor = root.mutable_endpoint(make_downstream_discovery(7));
      CASE_EXPECT_TRUE(ancestor != nullptr && ancestor->has_connection_handle());
      CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
      CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 7));
      CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
    } else if (use_grandparent) {
      CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 7));
    }
    if (move_above_grandparent) {
      // 7 and 4 share 3. Only the queued leaf consumes the invalidation for 9 immediately.
      auto upper = root.mutable_endpoint(make_downstream_discovery(9));
      CASE_EXPECT_TRUE(upper != nullptr && upper->has_connection_handle());
      CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 7));
      CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
      put_topology_peer(root, 9, 5);
      CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 7).dirty);
    } else {
      put_topology_peer(root, use_grandparent ? 7 : 2, 5);
    }
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
    CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
    advance_route(root);
    if (create_parent) {
      CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 6).dirty);
      CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 6));
    }
    CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
    CASE_EXPECT_EQ(create_parent || connect_grandparent, atapp::test_access::has_handle(connector, 3));
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
    pump_apps_until([]() { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(8), root, middle,
                    leaf);
    CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"queued"}));
    CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids == std::vector<atapp::app_id_t>({5}));
    CASE_EXPECT_EQ(0u, target->get_pending_message_count());
    CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
    return;
  }
  if (update == route_update::restore_same_parent || update == route_update::rebind_sibling ||
      update == route_update::restore_parent_first) {
    check_restored_route(root, middle, leaf, update);
    return;
  }
  if (update == route_update::move_shared_ancestor || update == route_update::sibling_deleted ||
      update == route_update::sibling_moved) {
    check_shared_ancestor(root, middle, leaf, update);
    return;
  }
  if (update == route_update::ready_intermediate) {
    auto *target = root.get_endpoint(4);
    CASE_EXPECT_TRUE(target != nullptr);
    if (!target) return;
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "pending"));
    CASE_EXPECT_EQ(1u, target->get_pending_message_count());
    put_topology_peer(root, 2, 5);
    // A ready business endpoint at 2 cannot intercept the queued leaf.
    auto parent = root.mutable_endpoint(make_downstream_discovery(2));
    CASE_EXPECT_TRUE(parent && parent->get_ready_connection_handle() != nullptr);
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
    CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 4));
    advance_route(root);
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
    CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
    CASE_EXPECT_EQ(2u, atapp::test_access::handle_info(connector, 5).proxy_for_count);
    pump_apps_until([]() { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(8), root, middle,
                    leaf);
    CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"pending"}));
    CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids == std::vector<atapp::app_id_t>({5}));
    CASE_EXPECT_EQ(0u, target->get_pending_message_count());
    CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
    return;
  }
  if (update == route_update::compressed_route || update == route_update::compressed_route_deleted ||
      update == route_update::compressed_route_pending) {
    root.remove_endpoint(4);
    put_topology_peer(root, 2, 5);
    put_topology_peer(root, 4, 2);
    CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(4)) != nullptr);
    CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "before-move"));
    pump_apps_until([]() { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(8), root, middle,
                    leaf);
    CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"before-move"}));
    CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids == std::vector<atapp::app_id_t>({5}));
    check_return_to_original_proxy(root, middle, leaf, update);
    return;
  }
  const bool shared = update == route_update::shared_suspended || update == route_update::shared_active;
  if (shared) {
    // Create the proxy record after 5 has connected, so it never received the bus ready event.
    put_topology_peer(root, 6, 5);
    CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(6)) != nullptr);
    CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 6));
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 5));
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 6));
  }
  if (update == route_update::topology_with_discovery || update == route_update::shared_active) {
    root.get_service_discovery_module()->get_global_discovery().add_node(make_downstream_discovery(4));
  }
  root.tick();
  if (update != route_update::shared_active) atapp::test_access::set_unready(connector, 3);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "old"));
  if (update != route_update::shared_active && !wait_for_passive_proxy(root, 3)) {
    return;
  }

  // The old physical binding is 3 until the pending batch is prepared.
  if (update == route_update::registry_only || update == route_update::revert_before_event) {
    put_before_connector_notification(root, 4, 5);
  } else if (update == route_update::move_ancestor) {
    // The immediate parent of 4 stays the same. Only 2 moves from 3 to 5.
    put_topology_peer(root, 2, 5);
  } else {
    put_topology_peer(root, 4, 5);
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
    CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
    if (shared) {
      CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 5));
      CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 6));
    }
  }
  const unsigned char control[] = "control";
  atbus::node::send_data_options_t options;
  CASE_EXPECT_EQ(0, bus->send_data(4, 111, gsl::span<const unsigned char>{control, sizeof(control) - 1}, options));
  if (update == route_update::shared_suspended) {
    // Recovery must wake the existing queue even if no new application message arrives.
    atapp::test_access::set_sys_now(root.get_next_tick_time());
    root.tick();
    pump_apps_until([]() { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(8), root, middle,
                    leaf);
    CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"control", "old"}));
  }
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "new"));
  // A registry-only update has no notification. The next send still checks the pending route.
  advance_route(root);
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  auto delivered = []() { return g_topo_test_ctx.received_message_count >= 3; };
  pump_apps_until(delivered, std::chrono::seconds(8), root, middle, leaf);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"control", "old", "new"}));
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids == std::vector<atapp::app_id_t>({5, 5, 5}));
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
  auto *target = root.get_endpoint(4);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target != nullptr) CASE_EXPECT_EQ(0u, target->get_pending_message_count());
  if ((update == route_update::revert_before_event || update == route_update::move_ancestor) && delivered()) {
    check_return_to_original_proxy(root, middle, leaf, update);
  }
}

#endif

}  // namespace

#if !defined(NDEBUG)
CASE_TEST(atapp_topology_change, patrol_requires_two_idle_rounds_after_access) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_patrol_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  CASE_EXPECT_TRUE(patrol::interval(root) == std::chrono::minutes(30));
  auto ep = make_handleless_endpoint(root, 8);
  auto named = make_handleless_endpoint(root, 0);
  CASE_EXPECT_TRUE(ep && named && !ep->has_connection_handle() && !named->has_connection_handle());
  if (!ep || !named) return;
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  CASE_EXPECT_TRUE(patrol::wakers(root) >= 2);
  patrol::lose_wakers(root);
  atapp::atapp_endpoint::weak_ptr_t idle = ep, accessed = named;
  ep.reset();
  named.reset();
  using logger = atfw::util::log::log_wrapper;
  auto *sink = logger::mutable_log_cat(logger::categorize_t::DEFAULT);
  CASE_EXPECT_TRUE(sink != nullptr);
  if (!sink) return;
  size_t warnings = 0;
  auto level = sink->get_level();
  sink->set_level(atfw::util::log::log_level::kWarning);
  sink->add_sink([&](const atfw::util::log::log_formatter::caller_info_t &caller, atfw::util::nostd::string_view text) {
    if (caller.level_id == atfw::util::log::log_level::kWarning &&
        text.find("idle-") != atfw::util::nostd::string_view::npos) {
      ++warnings;
    }
  });
  auto restore_log = gsl::finally([&]() {
    sink->pop_sink();
    sink->set_level(level);
  });
  patrol::round(root);
  CASE_EXPECT_FALSE(idle.expired());
  CASE_EXPECT_EQ(0u, warnings);
  CASE_EXPECT_TRUE(root.get_endpoint("idle-0") != nullptr);
  patrol::advance(root, std::chrono::minutes(29));
  CASE_EXPECT_FALSE(idle.expired());
  patrol::advance(root, std::chrono::minutes(1));
  patrol::finish(root);
  CASE_EXPECT_TRUE(idle.expired());
  CASE_EXPECT_FALSE(accessed.expired());
  CASE_EXPECT_EQ(1u, warnings);
  patrol::round(root);
  CASE_EXPECT_TRUE(accessed.expired());
  CASE_EXPECT_EQ(2u, warnings);
  patrol::round(root);
  CASE_EXPECT_EQ(2u, warnings);
}

CASE_TEST(atapp_topology_change, patrol_requires_two_rounds_for_name_only_and_dual_index_endpoints) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto old = make_handleless_endpoint(root, 8);
  auto both = make_handleless_endpoint(root, 9);
  CASE_EXPECT_TRUE(old && both);
  if (!old || !both) return;
  atapp::test_access::set_sys_now(old->get_gc_timepoint());
  patrol::lose_wakers(root);
  // Only the name still owns the old endpoint, even though its ID is nonzero.
  CASE_EXPECT_EQ(1u, patrol::by_id(root).erase(8));
  atapp::atapp_endpoint::weak_ptr_t name_only = old, dual_index = both;
  old.reset();
  both.reset();
  patrol::round(root);
  CASE_EXPECT_FALSE(name_only.expired());
  CASE_EXPECT_FALSE(dual_index.expired());

  auto current = make_handleless_endpoint(root, 8, "current");
  CASE_EXPECT_TRUE(current != nullptr);
  patrol::round(root);
  CASE_EXPECT_TRUE(name_only.expired());
  CASE_EXPECT_TRUE(dual_index.expired());
  CASE_EXPECT_TRUE(root.get_endpoint("idle-8") == nullptr);
  CASE_EXPECT_EQ(current.get(), root.get_endpoint(8));
  CASE_EXPECT_EQ(current.get(), root.get_endpoint("current"));
}

CASE_TEST(atapp_topology_change, direct_discovery_update_preserves_endpoint_identity_and_indexes) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  put_topology_peer(root, 4, root.get_app_id());
  auto old = root.mutable_endpoint(make_downstream_discovery(4, "worker"));
  auto current = make_handleless_endpoint(root, 5, "other");
  CASE_EXPECT_TRUE(old && current && old->has_connection_handle());
  if (!old || !current) return;
  atapp::test_access::set_ready(root.get_atbus_connector(), 4);
  auto replacement = make_downstream_discovery(5, "worker");
  current->test_update_discovery(replacement);
  CASE_EXPECT_TRUE(root.get_endpoint("other") == nullptr);
  CASE_EXPECT_EQ(current.get(), root.get_endpoint("worker"));
  CASE_EXPECT_EQ(old.get(), root.get_endpoint(4));
  // The incoming ID selects the destination even when the update arrives via the old endpoint.
  auto refreshed = make_downstream_discovery(5, "worker");
  old->test_update_discovery(refreshed);
  CASE_EXPECT_EQ(4u, old->get_id());
  CASE_EXPECT_TRUE(current->get_discovery() == refreshed);
  root.remove_endpoint(5);
  atapp::atapp_endpoint::weak_ptr_t watcher = current;
  current.reset();
  CASE_EXPECT_TRUE(watcher.expired());
  CASE_EXPECT_TRUE(root.get_endpoint("worker") == nullptr && root.get_endpoint("other") == nullptr);
  atapp::test_access::set_sys_now(old->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(4) == nullptr);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(root.get_atbus_connector(), 4));
}

CASE_TEST(atapp_topology_change, direct_discovery_put_replaces_and_restores_name) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  put_topology_peer(root, 4, root.get_app_id());
  auto node = make_downstream_discovery(4, "worker");
  root.get_service_discovery_module()->get_global_discovery().add_node(node);
  auto old = root.mutable_endpoint(node);
  CASE_EXPECT_TRUE(old && old->has_connection_handle());
  if (!old || !old->has_connection_handle()) return;
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "pending"));
  old->test_update_discovery(make_downstream_discovery(5, "worker"));
  CASE_EXPECT_TRUE(root.get_endpoint("worker") == nullptr && root.get_endpoint(5) == nullptr);
  CASE_EXPECT_EQ(old.get(), root.get_endpoint(4));
  CASE_EXPECT_EQ(1u, old->get_pending_message_count());
  CASE_EXPECT_TRUE(old->get_discovery() == node && root.get_discovery_node_by_name("worker") == node);
  const auto deadline = old->get_gc_timepoint();
  // An incremental PUT of the same node must restore its name and cancel replacement GC.
  old->test_update_discovery(old->get_discovery());
  CASE_EXPECT_EQ(old.get(), root.get_endpoint("worker"));
  atapp::test_access::set_ready(root.get_atbus_connector(), 4);
  atapp::test_access::set_sys_now(deadline);
  root.tick();
  CASE_EXPECT_EQ(old.get(), root.get_endpoint(4));
  CASE_EXPECT_EQ(old.get(), root.get_endpoint("worker"));
}

CASE_TEST(atapp_topology_change, direct_discovery_put_notifies_after_indexing) {
  struct observer : atapp::atapp_connector_impl {
    explicit observer(atapp::app &owner) : atapp_connector_impl(owner) {}
    uint32_t get_address_type(const atbus::channel::channel_address_t &) const noexcept override { return 0; }
    void on_discovery_event(atapp::etcd_discovery_action_t action, const atapp::etcd_discovery_node::ptr_t &node,
                            bool route_changed) override {
      if (action != atapp::etcd_discovery_action_t::kPut || !node) return;
      CASE_EXPECT_TRUE(route_changed);
      ++puts;
      auto *ep = get_owner()->get_endpoint(node->get_discovery_info().id());
      CASE_EXPECT_TRUE(ep && ep == get_owner()->get_endpoint(node->get_discovery_info().name()) &&
                       ep->get_discovery() == node);
    }
    size_t puts = 0;
  };
  atapp::app root;
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto ep = make_handleless_endpoint(root, 0, "worker");
  auto connector = root.add_connector<observer>();
  CASE_EXPECT_TRUE(ep && connector);
  if (!ep || !connector) return;
  auto node = make_downstream_discovery(4, "worker");
  ep->test_update_discovery(node);
  CASE_EXPECT_EQ(ep.get(), root.get_endpoint(4));
  CASE_EXPECT_EQ(1u, connector->puts);
  ep->test_update_discovery(node);
  CASE_EXPECT_EQ(2u, connector->puts);
  auto standalone = atapp::atapp_endpoint::create(root);
  standalone->test_update_discovery(node);
  CASE_EXPECT_TRUE(standalone->get_discovery() == node);
  CASE_EXPECT_EQ(ep.get(), root.get_endpoint("worker"));
  CASE_EXPECT_EQ(2u, connector->puts);
}

CASE_TEST(atapp_topology_change, discovery_reentry_updates_indexes_without_nested_notifications) {
  struct observer : atapp::atapp_connector_impl {
    explicit observer(atapp::app &owner) : atapp_connector_impl(owner) {}
    uint32_t get_address_type(const atbus::channel::channel_address_t &) const noexcept override { return 0; }
    void on_discovery_event(atapp::etcd_discovery_action_t action, const atapp::etcd_discovery_node::ptr_t &node,
                            bool route_changed) override {
      if (action != atapp::etcd_discovery_action_t::kPut || !node) return;
      CASE_EXPECT_TRUE(route_changed);
      puts.push_back(node->get_discovery_info().id());
      // Reenter only once so a missing guard fails the count instead of recursing indefinitely.
      if (puts.size() != 1) return;
      auto *ep = get_owner()->get_endpoint(4);
      auto *other = get_owner()->get_endpoint(5);
      CASE_EXPECT_TRUE(ep && other);
      if (!ep || !other) return;
      auto original = node;
      ep->test_update_discovery(node);
      ep->test_update_discovery(renamed);
      CASE_EXPECT_TRUE(node == original);
      CASE_EXPECT_TRUE(ep->get_discovery() == renamed);
      CASE_EXPECT_EQ(ep, get_owner()->get_endpoint(renamed->get_discovery_info().name()));
      CASE_EXPECT_TRUE(get_owner()->get_endpoint(original->get_discovery_info().name()) == nullptr);
      const auto old_name = other->get_name();
      auto updated = make_downstream_discovery(5, old_name == "first" ? "second" : "first");
      other->test_update_discovery(updated);
      CASE_EXPECT_TRUE(other->get_discovery() == updated);
      CASE_EXPECT_TRUE(get_owner()->get_endpoint(old_name) == nullptr);
      CASE_EXPECT_EQ(other, get_owner()->get_endpoint(other->get_name()));
    }
    std::vector<uint64_t> puts;
    atapp::etcd_discovery_node::ptr_t renamed;
  };
  atapp::app root;
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto ep = make_handleless_endpoint(root, 4, "initial");
  auto other = make_handleless_endpoint(root, 5);
  auto connector = root.add_connector<observer>();
  CASE_EXPECT_TRUE(ep && other && connector);
  if (!ep || !other || !connector) return;
  for (bool manual : {false, true}) {
    connector->puts.clear();
    connector->renamed = make_downstream_discovery(4, manual ? "manual" : "watch");
    if (manual) {
      ep->test_update_discovery(ep->get_discovery());
    } else {
      root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, ep->get_discovery());
    }
    CASE_EXPECT_TRUE(connector->puts == std::vector<uint64_t>({4}));
    other->test_update_discovery(other->get_discovery());
    ep->test_update_discovery(ep->get_discovery());
    CASE_EXPECT_TRUE(connector->puts == std::vector<uint64_t>({4, 5, 4}));
  }
}

CASE_TEST(atapp_topology_change, discovery_reentry_without_cached_endpoint) {
  using action_t = atapp::etcd_discovery_action_t;
  struct observer : atapp::atapp_connector_impl {
    explicit observer(atapp::app &owner) : atapp_connector_impl(owner) {}
    uint32_t get_address_type(const atbus::channel::channel_address_t &) const noexcept override { return 0; }
    void on_discovery_event(action_t action, const atapp::etcd_discovery_node::ptr_t &node,
                            bool route_changed) override {
      CASE_EXPECT_TRUE(route_changed);
      events.push_back(action);
      if (events.size() != 1) return;
      get_owner()->trigger_event_on_discovery_event(action_t::kPut, node);
      get_owner()->trigger_event_on_discovery_event(action_t::kDelete, node);
    }
    std::vector<action_t> events;
  };
  atapp::app root;
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.add_connector<observer>();
  auto node = make_downstream_discovery(4);
  for (auto action : {action_t::kPut, action_t::kDelete}) {
    connector->events.clear();
    root.trigger_event_on_discovery_event(action, node);
    CASE_EXPECT_TRUE(connector->events == std::vector<action_t>({action}));
    CASE_EXPECT_TRUE(root.get_endpoint(4) == nullptr);
  }
}

CASE_TEST(atapp_topology_change, only_remote_response_defers_replacement_gc) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  put_topology_peer(root, 4, root.get_app_id());
  auto ep = root.mutable_endpoint(make_downstream_discovery(4));
  auto connector = root.get_atbus_connector();
  atapp::test_access::set_ready(connector, 4);
  CASE_EXPECT_TRUE(ep && ep->get_ready_connection_handle());
  if (!ep || !ep->get_ready_connection_handle()) return;
  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut,
                                        make_downstream_discovery(5, "downstream-4"));
  const auto deadline = ep->get_gc_timepoint();
  atapp::test_access::set_sys_now(deadline - std::chrono::seconds(1));
  root.tick();
  // The same error can be generated locally or arrive from a remote relay.
  connector->on_receive_forward_response(root.get_id(), ep->get_ready_connection_handle(), 100, 1,
                                         EN_ATBUS_ERR_NODE_TIMEOUT, {}, nullptr);
  CASE_EXPECT_TRUE(ep->get_gc_timepoint() == deadline);
  connector->on_receive_forward_response(3, ep->get_id(), 100, 2, EN_ATBUS_ERR_NODE_TIMEOUT, {}, nullptr);
  const auto extended = ep->get_gc_timepoint();
  CASE_EXPECT_TRUE(extended > deadline);
  atapp::test_access::set_sys_now(deadline);
  root.tick();
  CASE_EXPECT_EQ(ep.get(), root.get_endpoint(4));
  atapp::test_access::set_sys_now(extended);
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(4) == nullptr);
}

CASE_TEST(atapp_topology_change, discovery_put_keeps_replacement_waker_until_deadline) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  put_topology_peer(root, 4, root.get_app_id());
  auto ep = root.mutable_endpoint(make_downstream_discovery(4));
  CASE_EXPECT_TRUE(ep != nullptr);
  if (!ep) return;
  atapp::test_access::set_ready(root.get_atbus_connector(), 4);
  // Consume the initial ready wakeup before scheduling the replacement GC.
  atapp::test_access::set_sys_now(root.get_next_tick_time());
  root.tick();
  CASE_EXPECT_EQ(0u, patrol::wakers(root));
  auto *handle = ep->get_ready_connection_handle();
  CASE_EXPECT_TRUE(handle != nullptr);

  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut,
                                        make_downstream_discovery(5, "downstream-4"));
  const auto deadline = ep->get_gc_timepoint();
  CASE_EXPECT_EQ(1u, patrol::wakers(root));
  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, make_downstream_discovery(4, "backup"));
  CASE_EXPECT_EQ(1u, patrol::wakers(root));
  atapp::test_access::set_sys_now(deadline - std::chrono::milliseconds(1));
  root.tick();
  CASE_EXPECT_EQ(1u, patrol::wakers(root));
  atapp::test_access::set_sys_now(deadline);
  root.tick();
  CASE_EXPECT_EQ(0u, patrol::wakers(root));
  CASE_EXPECT_EQ(ep.get(), root.get_endpoint(4));
  CASE_EXPECT_EQ(ep.get(), root.get_endpoint("backup"));
  CASE_EXPECT_EQ(handle, ep->get_ready_connection_handle());
}

CASE_TEST(atapp_topology_change, patrol_rechecks_replaced_endpoint_after_discovery_put) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  for (auto id : {3u, 4u}) {
    put_topology_peer(root, id, root.get_app_id());
    auto ep = root.mutable_endpoint(make_downstream_discovery(id));
    CASE_EXPECT_TRUE(ep && ep->has_connection_handle());
    atapp::test_access::set_ready(connector, id);
    const auto name = "downstream-" + std::to_string(id);
    root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut,
                                          make_downstream_discovery(id + 10, name.c_str()));
  }
  auto *old = root.get_endpoint(4);
  CASE_EXPECT_TRUE(old != nullptr);
  if (!old) return;
  patrol::lose_wakers(root);
  atapp::test_access::set_sys_now(old->get_gc_timepoint());
  patrol::round(root);
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 3));
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, make_downstream_discovery(4, "backup"));
  patrol::round(root);
  CASE_EXPECT_TRUE(root.get_endpoint(3) == nullptr);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_EQ(old, root.get_endpoint("backup"));
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
}

CASE_TEST(atapp_topology_change, patrol_rechecks_handle_and_preserves_ready_peer) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  for (auto id : {3u, 4u, 5u}) {
    put_topology_peer(root, id, root.get_app_id());
    auto ep = root.mutable_endpoint(make_downstream_discovery(id));
    CASE_EXPECT_TRUE(ep && ep->has_connection_handle());
    auto state = atapp::test_access::handle_info(connector, id);
    CASE_EXPECT_TRUE(state.timer_handle.expired());
    CASE_EXPECT_EQ(0u, state.attempts);
  }
  patrol::lose_wakers(root);
  patrol::round(root);
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_TRUE(root.get_endpoint(4) != nullptr);
  atapp::test_access::set_ready(connector, 5);
  patrol::round(root);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, 4));
  patrol::round(root);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 4));
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 5));
  auto *ep = root.get_endpoint(4);
  CASE_EXPECT_TRUE(ep && !ep->has_connection_handle());
  if (!ep) return;
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(4) == nullptr);
}

CASE_TEST(atapp_topology_change, patrol_restores_lost_topology_timer_on_ready_handle) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 4, root.get_app_id());
  auto node = make_downstream_discovery(4);
  root.get_service_discovery_module()->get_global_discovery().add_node(node);
  auto ep = root.mutable_endpoint(node);
  atapp::test_access::set_ready(connector, 4);
  delete_topology_peer(root, 4);
  auto state = atapp::test_access::handle_info(connector, 4);
  CASE_EXPECT_TRUE(ep && atapp::test_access::has_lost_topology(connector, 4) && !state.timer_handle.expired());
  if (!ep || state.timer_handle.expired()) return;
  root.remove_custom_timer(state.timer_handle);
  atapp::test_access::set_sys_now(state.lost_topology_timeout - std::chrono::seconds(1));
  atapp::endpoint_check_test::round(root);
  const auto repaired = atapp::test_access::handle_info(connector, 4);
  CASE_EXPECT_TRUE(!repaired.timer_handle.expired() && atapp::test_access::is_ready(connector, 4));
  CASE_EXPECT_TRUE(repaired.pending_timer_timeout == state.lost_topology_timeout);
  atapp::test_access::set_sys_now(state.lost_topology_timeout);
  root.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 4));
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  CASE_EXPECT_TRUE(root.get_discovery_node_by_id(4) == node);
}

CASE_TEST(atapp_topology_change, patrol_releases_only_idle_unregistered_atbus_endpoints) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  for (auto id : {3u, 4u, 5u, 6u}) {
    put_topology_peer(root, id, root.get_app_id());
    auto ep = root.mutable_endpoint(make_downstream_discovery(id));
    CASE_EXPECT_TRUE(ep && ep->has_connection_handle());
    atapp::test_access::set_ready(connector, id);
    delete_topology_peer(root, id);
    CASE_EXPECT_TRUE(!root.get_discovery_node_by_id(id) && !root.get_topology_peer(id));
  }
  atapp::test_access::set_sys_now(root.get_next_tick_time());
  patrol::round(root);
  for (auto id : {3u, 4u, 5u, 6u}) {
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, id));
  }
  auto timer = atapp::test_access::handle_info(connector, 3).timer_handle;
  CASE_EXPECT_FALSE(timer.expired());
  // Access, discovery alone and topology alone must each cancel the first observation.
  CASE_EXPECT_TRUE(root.get_endpoint("downstream-4") != nullptr);
  root.get_service_discovery_module()->get_global_discovery().add_node(make_downstream_discovery(5));
  put_topology_peer(root, 6, root.get_app_id());
  patrol::round(root);
  CASE_EXPECT_TRUE(timer.expired());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_TRUE(root.get_endpoint(3) == nullptr && root.get_endpoint("downstream-3") == nullptr);
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
  patrol::round(root);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 4));
  CASE_EXPECT_TRUE(root.get_endpoint(4) == nullptr);
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 5));
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 6));
  CASE_EXPECT_TRUE(root.get_discovery_node_by_id(5) && root.get_topology_peer(6));
}

CASE_TEST(atapp_topology_change, patrol_restores_pending_and_gc_wakers) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  reset_topo_test_context();
  setup_forward_response_callback(root, "patrol");
  auto pending = make_handleless_endpoint(root, 8);
  auto idle = make_handleless_endpoint(root, 9);
  CASE_EXPECT_TRUE(pending && idle);
  if (!pending || !idle) return;
  CASE_EXPECT_EQ(0, send_test_message(root, 8, "queued"));
  const auto timeout = pending->get_next_pending_message_timeout();
  CASE_EXPECT_TRUE(timeout < idle->get_gc_timepoint());
  patrol::lose_wakers(root);
  patrol::round(root);
  CASE_EXPECT_EQ(2u, patrol::wakers(root));
  CASE_EXPECT_EQ(1u, pending->get_pending_message_count());
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
  atapp::test_access::set_sys_now(timeout);
  root.tick();
  CASE_EXPECT_EQ(0u, pending->get_pending_message_count());
  CASE_EXPECT_EQ(1, g_topo_test_ctx.forward_response_count);
  CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_topo_test_ctx.last_forward_response_error);
  atapp::test_access::set_sys_now(idle->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(8) == nullptr && root.get_endpoint(9) == nullptr);
  CASE_EXPECT_EQ(0u, patrol::wakers(root));
  CASE_EXPECT_EQ(1, g_topo_test_ctx.forward_response_count);
}

CASE_TEST(atapp_topology_change, patrol_restores_ready_custom_connector_without_registration) {
  struct custom_connector : atapp::atapp_connector_impl {
    explicit custom_connector(atapp::app &owner) : atapp_connector_impl(owner) { register_protocol("localtest"); }
    uint32_t get_address_type(const atbus::channel::channel_address_t &) const noexcept override {
      return static_cast<uint32_t>(address_type_t::kDuplex);
    }
    int32_t on_start_connect(const atapp::etcd_discovery_node &, atapp::atapp_endpoint &,
                             const atbus::channel::channel_address_t &,
                             const atapp::atapp_connection_handle::ptr_t &handle) override {
      connection = handle;
      return 0;
    }
    int32_t on_send_forward_request(atapp::atapp_connection_handle *, int32_t, uint64_t *,
                                    gsl::span<const unsigned char>, const atapp::protocol::atapp_metadata *) override {
      ++sent;
      return 0;
    }
    atapp::atapp_connection_handle::ptr_t connection;
    int sent = 0;
  };
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.add_connector<custom_connector>();
  atapp::protocol::atapp_discovery info;
  info.set_id(8);
  info.set_name("localtest");
  info.add_listen("localtest://localhost:1");
  auto node = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  node->copy_from(info, atapp::etcd_data_version(), 0);
  auto ep = root.mutable_endpoint(node);
  CASE_EXPECT_TRUE(ep && connector->connection);
  if (!ep || !connector->connection) return;
  CASE_EXPECT_EQ(0, send_test_message(root, 8, "queued"));
  connector->connection->set_ready();
  patrol::lose_wakers(root);
  patrol::round(root);
  atapp::test_access::set_sys_now(root.get_next_tick_time());
  root.tick();
  CASE_EXPECT_EQ(1, connector->sent);
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  patrol::round(root);
  patrol::round(root);
  CASE_EXPECT_EQ(ep.get(), root.get_endpoint(8));
  CASE_EXPECT_EQ(connector->connection.get(), ep->get_ready_connection_handle());
}

CASE_TEST(atapp_topology_change, patrol_preserves_unregistered_pending_and_downstream) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "bind to 3"));
  auto proxy = root.mutable_endpoint(make_downstream_discovery(3));
  CASE_EXPECT_TRUE(proxy && proxy->has_connection_handle());
  atapp::test_access::set_ready(connector, 3);
  put_topology_peer(root, 8, root.get_app_id());
  auto pending = root.mutable_endpoint(make_downstream_discovery(8));
  CASE_EXPECT_TRUE(pending && pending->has_connection_handle());
  if (!pending) return;
  CASE_EXPECT_EQ(0, send_test_message(root, 8, "queued"));
  // The idle physical binding of 4 to 3 survives the intermediate DELETE until revalidation.
  delete_topology_peer(root, 2);
  for (auto id : {3u, 8u}) {
    delete_topology_peer(root, id);
    CASE_EXPECT_TRUE(!root.get_discovery_node_by_id(id) && !root.get_topology_peer(id));
  }
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  patrol::lose_wakers(root);
  patrol::round(root);
  patrol::round(root);
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 3));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, 8));
  CASE_EXPECT_EQ(1u, pending->get_pending_message_count());
  // A timeout already overdue at inspection must still be delivered by the normal tick.
  patrol::lose_wakers(root);
  atapp::test_access::set_sys_now(pending->get_next_pending_message_timeout());
  patrol::round(root);
  root.tick();
  CASE_EXPECT_EQ(0u, pending->get_pending_message_count());
}

CASE_TEST(atapp_topology_change, patrol_preserves_pending_messages_and_shared_proxy) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;
  auto connector = root.get_atbus_connector();
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "queued"));
  if (!wait_for_passive_proxy(root, 3)) {
    return;
  }
  patrol::round(root);
  patrol::round(root);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  for (auto id : {3u, 4u}) {
    CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, id));
  }
  auto *ep = root.get_endpoint(4);
  CASE_EXPECT_TRUE(ep && ep->get_pending_message_count() == 1);
  if (!ep) return;
  atapp::test_access::set_sys_now(ep->get_next_pending_message_timeout());
  root.tick();
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, patrol_reloads_interval_and_batch_limits) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_patrol_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  CASE_EXPECT_EQ(1800, root.get_origin_configure().timer().endpoint_leak_check_interval().seconds());
  CASE_EXPECT_EQ(30u, root.get_origin_configure().timer().endpoint_leak_check_batch_size());
  CASE_EXPECT_EQ(0, root.get_origin_configure().timer().endpoint_leak_check_batch_timeout().seconds());
  CASE_EXPECT_EQ(16000000, root.get_origin_configure().timer().endpoint_leak_check_batch_timeout().nanos());
  for (uint64_t id = 100; id < 103; ++id) {
    make_handleless_endpoint(root, id);
  }
  auto *ep = root.get_endpoint(100);
  CASE_EXPECT_TRUE(ep != nullptr);
  if (!ep) return;
  patrol::lose_wakers(root);
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  patrol::advance(root, std::chrono::minutes(6));

  const char *interval = "ATAPP_TIMER_ENDPOINT_LEAK_CHECK_INTERVAL";
  const char *gc = "ATAPP_TIMER_ENDPOINT_GC_TIMEOUT";
  const char *batch = "ATAPP_TIMER_ENDPOINT_LEAK_CHECK_BATCH_SIZE";
  const char *timeout = "ATAPP_TIMER_ENDPOINT_LEAK_CHECK_BATCH_TIMEOUT";
  {
    const auto old_interval = atfw::util::file_system::getenv(interval);
    const auto old_gc = atfw::util::file_system::getenv(gc);
    const auto old_batch = atfw::util::file_system::getenv(batch);
    const auto old_timeout = atfw::util::file_system::getenv(timeout);
    auto restore_env = gsl::finally([&]() {
      set_variable(interval, old_interval);
      set_variable(gc, old_gc);
      set_variable(batch, old_batch);
      set_variable(timeout, old_timeout);
    });
    CASE_EXPECT_EQ(0, set_variable(interval, "1s"));
    CASE_EXPECT_EQ(0, root.reload());
    CASE_EXPECT_TRUE(patrol::interval(root) == std::chrono::minutes(4));  // Lost topology timeout is 120s.
    CASE_EXPECT_EQ(0, set_variable(gc, "3m"));
    CASE_EXPECT_EQ(0, root.reload());
    CASE_EXPECT_TRUE(patrol::interval(root) == std::chrono::minutes(6));
    reload_with_idle_proxy_timeout(root, "4m");
    CASE_EXPECT_TRUE(patrol::interval(root) == std::chrono::minutes(8));
    CASE_EXPECT_EQ(0, set_variable(gc, old_gc));
    CASE_EXPECT_EQ(0, set_variable(interval, "7m"));
    CASE_EXPECT_EQ(0, set_variable(batch, "1"));
    CASE_EXPECT_EQ(0, root.reload());
    CASE_EXPECT_TRUE(patrol::interval(root) == std::chrono::minutes(7));
    patrol::advance(root, std::chrono::minutes(1));
    patrol::finish(root);
    patrol::advance(root, std::chrono::minutes(6));
    CASE_EXPECT_EQ(3u, patrol::endpoints(root));
    patrol::advance(root, std::chrono::minutes(1));
    CASE_EXPECT_EQ(2u, patrol::endpoints(root));

    CASE_EXPECT_EQ(0, set_variable(batch, "30"));
    CASE_EXPECT_EQ(0, set_variable(timeout, "1ms"));
    CASE_EXPECT_EQ(0, root.reload());
  }
  CASE_EXPECT_EQ(1000000, root.get_origin_configure().timer().endpoint_leak_check_batch_timeout().nanos());
  // Keep the first release in its synchronous log callback until the batch budget is spent.
  {
    using logger = atfw::util::log::log_wrapper;
    auto *sink = logger::mutable_log_cat(logger::categorize_t::DEFAULT);
    CASE_EXPECT_TRUE(sink != nullptr);
    if (!sink) return;
    sink->add_sink([](const atfw::util::log::log_formatter::caller_info_t &, atfw::util::nostd::string_view text) {
      if (text.find("release leaked endpoint") != atfw::util::nostd::string_view::npos) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
    auto restore_log = gsl::finally([&]() { sink->pop_sink(); });
    root.tick();
    CASE_EXPECT_EQ(1u, patrol::endpoints(root));
  }

  // Restoring the longer interval must not pause the current batch sequence.
  CASE_EXPECT_EQ(0, root.reload());
  CASE_EXPECT_EQ(16000000, root.get_origin_configure().timer().endpoint_leak_check_batch_timeout().nanos());
  patrol::finish(root);
  CASE_EXPECT_EQ(0u, patrol::endpoints(root));
}

CASE_TEST(atapp_topology_change, patrol_callback_erases_next_endpoint) { check_patrol_callback_mutation(false); }

CASE_TEST(atapp_topology_change, patrol_callback_rehashes_index) { check_patrol_callback_mutation(true); }

CASE_TEST(atapp_topology_change, patrol_batches_releases_and_skips_recreated_endpoint) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  for (uint64_t id = 100; id < 300; ++id) {
    make_handleless_endpoint(root, id);
  }
  CASE_EXPECT_EQ(200u, patrol::endpoints(root));
  auto *ep = root.get_endpoint(100);
  CASE_EXPECT_TRUE(ep != nullptr);
  if (!ep) return;
  patrol::lose_wakers(root);
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  patrol::advance(root);
  // Losing the saved cursor makes the scan revisit entries in the same round.
  auto next = patrol::next_id(root);
  CASE_EXPECT_TRUE(next >= 100 && next < 300);
  if (next < 100 || next >= 300) return;
  root.remove_endpoint(next);
  patrol::finish(root);
  CASE_EXPECT_EQ(199u, patrol::endpoints(root));
  const uint64_t replacement_id = next == 100 ? 101 : 100;
  root.remove_endpoint(replacement_id);
  auto replacement = make_handleless_endpoint(root, replacement_id);
  CASE_EXPECT_TRUE(replacement != nullptr);
  if (!replacement) return;
  patrol::lose_wakers(root);
  atapp::test_access::set_sys_now(replacement->get_gc_timepoint());
  patrol::advance(root);
  CASE_EXPECT_TRUE(patrol::endpoints(root) >= 199u - 30u);
  CASE_EXPECT_TRUE(patrol::endpoints(root) > 1);
  patrol::finish(root);
  CASE_EXPECT_EQ(1u, patrol::endpoints(root));
  CASE_EXPECT_EQ(replacement.get(), root.get_endpoint(replacement_id));
}

CASE_TEST(atapp_topology_change, patrol_removes_only_expired_wakers_after_two_rounds) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto stale = atapp::atapp_endpoint::create(root);
  auto live = atapp::atapp_endpoint::create(root);
  const auto deadline = root.get_last_tick_time() + std::chrono::hours(3);
  stale->add_waker(deadline);
  live->add_waker(deadline);
  stale.reset();
  patrol::round(root);
  CASE_EXPECT_EQ(2u, patrol::wakers(root));
  patrol::round(root);
  CASE_EXPECT_EQ(1u, patrol::wakers(root));
  root.remove_endpoint(live);
  CASE_EXPECT_EQ(0u, patrol::wakers(root));
}

CASE_TEST(atapp_topology_change, patrol_callback_removes_next_waker) {
  using patrol = atapp::endpoint_check_test;
  atapp::app root;
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto live = atapp::atapp_endpoint::create(root);
  const auto deadline = root.get_last_tick_time() + std::chrono::hours(3);
  atapp::atapp_endpoint::create(root)->add_waker(deadline);
  live->add_waker(deadline + std::chrono::seconds(1));
  atapp::atapp_endpoint::create(root)->add_waker(deadline + std::chrono::seconds(2));
  patrol::round(root);
  CASE_EXPECT_EQ(3u, patrol::wakers(root));
  using logger = atfw::util::log::log_wrapper;
  auto *sink = logger::mutable_log_cat(logger::categorize_t::DEFAULT);
  CASE_EXPECT_TRUE(sink != nullptr);
  if (!sink) return;
  size_t warnings = 0;
  sink->add_sink([&](const atfw::util::log::log_formatter::caller_info_t &, atfw::util::nostd::string_view text) {
    if (text.find("release orphan endpoint waker") == atfw::util::nostd::string_view::npos) return;
    if (++warnings == 1) root.remove_endpoint(live);
  });
  auto restore_log = gsl::finally([&]() { sink->pop_sink(); });
  patrol::round(root);
  CASE_EXPECT_EQ(2u, warnings);
  CASE_EXPECT_EQ(0u, patrol::wakers(root));
}

CASE_TEST(atapp_topology_change, suspended_rebind_pending) { check_suspended_rebind(true); }

CASE_TEST(atapp_topology_change, suspended_rebind_empty) { check_suspended_rebind(false); }

CASE_TEST(atapp_topology_change, topology_put_during_timeout_warning) {
  check_timer_warning_recovery(warning_recovery::topology_ready);
}

CASE_TEST(atapp_topology_change, topology_put_during_timeout_preserves_retry) {
  check_timer_warning_recovery(warning_recovery::topology_unready);
}

CASE_TEST(atapp_topology_change, ready_during_retry_warning) {
  check_timer_warning_recovery(warning_recovery::retry_ready);
}

CASE_TEST(atapp_topology_change, ready_atbus_skips_unrequested_drain_notification) {
  atapp::app root;
  std::shared_ptr<counting_atbus_connector> connector;
  auto target = setup_counting_endpoint(root, connector);
  CASE_EXPECT_TRUE(target && target->has_connection_handle());
  if (!target || !target->has_connection_handle()) return;

  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "second"));
  atapp::test_access::set_ready(connector, 4);
  CASE_EXPECT_EQ(1, target->retry_pending_messages(root.get_last_tick_time(), 1));
  CASE_EXPECT_EQ(1, target->retry_pending_messages(root.get_last_tick_time()));
  CASE_EXPECT_TRUE(connector->notifications == std::vector<size_t>{1});

  atapp::test_access::set_unready(connector, 4);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "third"));
  target->request_pending_message_notification();
  atapp::test_access::set_ready(connector, 4);
  CASE_EXPECT_EQ(1, target->retry_pending_messages(root.get_last_tick_time()));
  CASE_EXPECT_EQ(0, target->retry_pending_messages(root.get_last_tick_time()));
  CASE_EXPECT_TRUE(connector->notifications == std::vector<size_t>({1, 1, 0}));
  CASE_EXPECT_TRUE(connector->sent == std::vector<std::string>({"first", "second", "third"}));
}

CASE_TEST(atapp_topology_change, drain_notifications_follow_rebound_handles) {
  atapp::app root;
  std::shared_ptr<counting_atbus_connector> bus;
  auto target = setup_counting_endpoint(root, bus);
  CASE_EXPECT_TRUE(target && target->has_connection_handle());
  if (!target || !target->has_connection_handle()) return;

  auto attach = [&](const std::shared_ptr<counting_atbus_connector> &connector, atapp::app_id_t id) {
    put_topology_peer(root, id, root.get_app_id());
    auto source = root.mutable_endpoint(make_downstream_discovery(id));
    atapp::test_access::set_ready(connector, id);
    auto *handle = source ? source->get_ready_connection_handle() : nullptr;
    atapp::test_access::set_unready(connector, id);
    if (handle) target->add_connection_handle(*handle);
    return handle;
  };
  CASE_EXPECT_TRUE(attach(bus, 7) != nullptr);

  // A separately registered instance is a custom connector, even when it uses the same transport.
  auto other = root.add_connector<counting_atbus_connector>();
  auto *first = attach(other, 5);
  auto *second = attach(other, 6);
  CASE_EXPECT_TRUE(first && second);
  if (!first || !second) return;
  auto drain = [&]() {
    atapp::test_access::set_ready(bus, 4);
    CASE_EXPECT_EQ(1, target->retry_pending_messages(root.get_last_tick_time()));
    atapp::test_access::set_unready(bus, 4);
  };
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "both"));
  drain();
  CASE_EXPECT_TRUE(other->notifications == std::vector<size_t>({1, 0}));
  target->remove_connection_handle(*first);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "one"));
  drain();
  CASE_EXPECT_TRUE(other->notifications == std::vector<size_t>({1, 0, 1, 0}));

  CASE_EXPECT_EQ(0, send_test_message(root, 4, "moved"));
  auto *source = root.get_endpoint(6);
  CASE_EXPECT_TRUE(source != nullptr);
  if (!source) return;
  source->add_connection_handle(*second);
  drain();
  // Both remaining handles only request one-shot notifications.
  CASE_EXPECT_TRUE(bus->notifications == std::vector<size_t>({1, 0, 1, 0, 1}));
  CASE_EXPECT_TRUE(bus->sent == std::vector<std::string>({"both", "one", "moved"}));
  CASE_EXPECT_EQ(0, send_test_message(root, 6, "own"));
  atapp::test_access::set_ready(other, 6);
  CASE_EXPECT_EQ(1, source->retry_pending_messages(root.get_last_tick_time()));
  CASE_EXPECT_TRUE(other->notifications == std::vector<size_t>({1, 0, 1, 0, 1, 1, 0}));
  CASE_EXPECT_TRUE(other->sent == std::vector<std::string>{"own"});
}

CASE_TEST(atapp_topology_change, unready_rebind_notifies_once_during_backoff) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  std::shared_ptr<counting_atbus_connector> bus;
  auto source = setup_counting_endpoint(root, bus);
  CASE_EXPECT_TRUE(source != nullptr);
  if (!source) return;
  atapp::test_access::set_ready(bus, 4);
  auto *handle = source->get_ready_connection_handle();
  CASE_EXPECT_TRUE(handle != nullptr);
  if (!handle) return;
  atapp::test_access::set_unready(bus, 4);
  const auto before = atapp::test_access::handle_info(bus, 4);
  auto target = atapp::atapp_endpoint::create(root);
  target->test_update_discovery(source->get_discovery());
  target->add_connection_handle(*handle);
  atapp::test_access::set_sys_now(root.get_next_tick_time());
  root.tick();
  CASE_EXPECT_TRUE(bus->notifications == std::vector<size_t>{0});
  CASE_EXPECT_EQ(0, target->retry_pending_messages(root.get_last_tick_time()));
  CASE_EXPECT_TRUE(bus->notifications == std::vector<size_t>{0});
  const auto after = atapp::test_access::handle_info(bus, 4);
  CASE_EXPECT_TRUE(after.exists && after.timer_handle.expired());
  CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
  CASE_EXPECT_TRUE(before.reconnect_next_timepoint == after.reconnect_next_timepoint);
}

CASE_TEST(atapp_topology_change, atbus_idle_check_only_after_last_drain) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  std::shared_ptr<counting_atbus_connector> bus;
  auto target = setup_counting_endpoint(root, bus);
  CASE_EXPECT_TRUE(target && target->has_connection_handle());
  if (!target || !target->has_connection_handle()) return;
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "active"));
  const auto before = atapp::test_access::handle_info(bus, 4);
  CASE_EXPECT_EQ(1, target->retry_pending_messages(target->get_next_pending_message_timeout()));
  CASE_EXPECT_TRUE(bus->notifications == std::vector<size_t>{1});
  const auto after = atapp::test_access::handle_info(bus, 4);
  CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
  CASE_EXPECT_TRUE(before.reconnect_next_timepoint == after.reconnect_next_timepoint);

  CASE_EXPECT_EQ(0, send_test_message(root, 4, "suspended"));
  if (!wait_for_passive_proxy(root, 4)) {
    return;
  }
  // Dropping an extra binding cannot request a per-batch drain notification.
  atapp::atapp_connection_handle extra;
  target->add_connection_handle(extra);
  target->remove_connection_handle(extra);
  CASE_EXPECT_EQ(1, target->retry_pending_messages(target->get_next_pending_message_timeout()));
  CASE_EXPECT_TRUE(bus->notifications == std::vector<size_t>({1, 1}));
  atapp::test_access::set_sys_now(target->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_TRUE(bus->notifications == std::vector<size_t>({1, 1, 0}));
  CASE_EXPECT_FALSE(target->has_connection_handle());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(bus, 4));
  CASE_EXPECT_TRUE(bus->sent.empty());
}

CASE_TEST(atapp_topology_change, release_idle_proxy_chain) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  auto connector = root.get_atbus_connector();
  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, release_until_shared_proxy) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 5, 3);
  auto sibling = root.mutable_endpoint(make_downstream_discovery(5));
  CASE_EXPECT_TRUE(sibling != nullptr);
  if (sibling == nullptr) return;
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "activate"));
  CASE_EXPECT_EQ(2u, atapp::test_access::handle_info(connector, 3).proxy_for_count);

  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 5));
  CASE_EXPECT_TRUE(sibling->has_connection_handle());

  root.remove_endpoint(5);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, unconnected_downstream_releases_handle_at_idle_gc) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;
  auto connector = root.get_atbus_connector();
  for (auto id : {2u, 4u}) {
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, id).timer_handle.expired());
  }
  root.remove_endpoint(4);
  auto ep = root.mutable_endpoint(make_downstream_discovery(3));
  CASE_EXPECT_TRUE(ep && ep->has_connection_handle());
  if (!ep) return;
  if (!wait_for_passive_proxy(root, 3)) {
    return;
  }
  CASE_EXPECT_TRUE(ep->has_connection_handle());
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(3) == nullptr);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_FALSE(ep->has_connection_handle());
}

CASE_TEST(atapp_topology_change, send_on_missing_route_retries_and_releases_empty_handle) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;
  root.remove_endpoint(4);
  auto connector = root.get_atbus_connector();
  auto ep = root.mutable_endpoint(make_downstream_discovery(3));
  CASE_EXPECT_TRUE(ep && ep->has_connection_handle());
  if (!ep) return;
  // Route disappeared before the connector received the disconnect event. Exercise the real send error.
  atapp::test_access::set_ready(connector, 3);
  CASE_EXPECT_TRUE(ep->get_ready_connection_handle() != nullptr);
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 3).timer_handle.expired());
  CASE_EXPECT_TRUE(root.get_bus_node()->get_endpoint(3) == nullptr);
  CASE_EXPECT_EQ(0, send_test_message(root, 3, "lost route"));
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 3));
  const auto state = atapp::test_access::handle_info(connector, 3);
  CASE_EXPECT_TRUE(state.timer_handle.expired());
  CASE_EXPECT_EQ(0u, state.attempts);
  if (!wait_for_passive_proxy(root, 3)) {
    return;
  }
  atapp::test_access::set_sys_now(ep->get_next_pending_message_timeout());
  root.tick();
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_FALSE(ep->has_connection_handle());
}

CASE_TEST(atapp_topology_change, proxy_backoff_without_pending_messages) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  auto connector = root.get_atbus_connector();
  auto restore_time =
      gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  root.tick();
  atapp::test_access::set_unready(connector, 2);

  if (!wait_for_passive_proxy(root, 2)) {
    return;
  }
  CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 2).attempts);
  atapp::test_access::set_sys_now(root.get_endpoint(4)->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, shared_proxy_survives_independent_timeouts_until_idle_gc) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;
  auto connector = root.get_atbus_connector();
  auto restore = gsl::finally([&]() {
    root.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  for (auto id : {5u, 6u}) {
    put_topology_peer(root, id, 3);
    CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(id)) != nullptr);
  }
  auto *first = root.get_endpoint(4);
  auto *second = root.get_endpoint(5);
  CASE_EXPECT_TRUE(first && second);
  if (!first || !second) return;
  std::vector<uint64_t> expired;
  root.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &, int32_t err) {
        CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, err);
        expired.push_back(sender.id);
        return 0;
      });
  root.tick();
  atapp::test_access::set_unready(connector, 3);
  const unsigned char payload[] = "queued";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, root.send_message(4, 101, data));
  atapp::test_access::set_sys_now(atapp::app::get_sys_now() + std::chrono::seconds(1));
  root.tick();
  CASE_EXPECT_EQ(0, root.send_message(5, 102, data));
  if (!wait_for_passive_proxy(root, 3)) {
    return;
  }

  CASE_EXPECT_EQ(3u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 5));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 6).attempts);
  CASE_EXPECT_TRUE(expired.empty());
  atapp::test_access::set_sys_now(first->get_next_pending_message_timeout());
  root.tick();
  CASE_EXPECT_TRUE(expired == std::vector<uint64_t>({4}));
  CASE_EXPECT_EQ(0u, first->get_pending_message_count());
  CASE_EXPECT_EQ(3u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  CASE_EXPECT_TRUE(second->has_connection_handle());
  atapp::test_access::set_sys_now(second->get_next_pending_message_timeout());
  root.tick();
  CASE_EXPECT_TRUE(expired == std::vector<uint64_t>({4, 5}));
  CASE_EXPECT_EQ(0u, second->get_pending_message_count());
  atapp::test_access::set_sys_now((std::max)(first->get_gc_timepoint(), second->get_gc_timepoint()));
  root.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 6));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, same_name_new_id_keeps_queues_separate) {
  atapp::app root;
  auto restore = gsl::finally([&]() {
    root.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  const bool ready = setup_suspended_proxy(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;
  auto connector = root.get_atbus_connector();
  std::vector<uint64_t> expired;
  root.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg, int32_t err) {
        CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, err);
        CASE_EXPECT_EQ(100 == msg.type ? 4u : 5u, sender.id);
        expired.push_back(sender.id);
        return 0;
      });
  put_topology_peer(root, 5, 3);
  auto fresh = make_downstream_discovery(5, "downstream-4");
  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, fresh);
  const unsigned char payload[] = "new";
  CASE_EXPECT_EQ(0, root.send_message(fresh, 101, gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
  auto *old = root.get_endpoint(4);
  auto *current = root.get_endpoint(5);
  CASE_EXPECT_TRUE(old != nullptr && current != nullptr && old != current);
  if (old == nullptr || current == nullptr) return;
  CASE_EXPECT_EQ(current, root.get_endpoint("downstream-4"));
  CASE_EXPECT_EQ(4u, old->get_id());
  CASE_EXPECT_EQ(1u, old->get_pending_message_count());
  CASE_EXPECT_EQ(1u, current->get_pending_message_count());
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, 5));
  const auto deadline = current->get_next_pending_message_timeout();
  if (!wait_for_passive_proxy(root, 3)) {
    return;
  }
  atapp::test_access::set_sys_now(deadline);
  root.tick();
  CASE_EXPECT_TRUE(expired == std::vector<uint64_t>({4, 5}));
  current = root.get_endpoint(5);
  CASE_EXPECT_TRUE(current != nullptr);
  if (current == nullptr) return;
  atapp::test_access::set_sys_now((std::max)(current->get_gc_timepoint(), old->get_gc_timepoint()));
  root.tick();
  for (auto id : {2u, 3u, 4u, 5u}) {
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, id));
    CASE_EXPECT_TRUE(root.get_endpoint(id) == nullptr);
  }
  CASE_EXPECT_TRUE(root.get_endpoint("downstream-4") == nullptr);
}

CASE_TEST(atapp_topology_change, delayed_topology_deletes_release_replaced_instances) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;
  root.remove_endpoint(4);
  auto connector = root.get_atbus_connector();
  auto &registry = root.get_service_discovery_module()->get_global_discovery();
  const unsigned char payload[] = "queued";
  for (auto id : {5u, 6u, 7u}) {
    put_topology_peer(root, id, 3);
    auto node = make_downstream_discovery(id, "worker");
    registry.add_node(node);
    root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, node);
    CASE_EXPECT_EQ(0, root.send_message(node, 100, gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
  }
  auto *current = root.get_endpoint(7);
  CASE_EXPECT_TRUE(current != nullptr && current == root.get_endpoint("worker"));
  if (!current) return;
  atapp::test_access::set_sys_now(current->get_next_pending_message_timeout());
  root.tick();
  CASE_EXPECT_EQ(3u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  // Restore the shared route after the queues expire. The current instance remains usable while
  // Delayed topology events remove the old instances independently of message retries.
  atapp::app proxy;
  const auto conf = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  const char *args[] = {"proxy", "-c", conf.c_str(), "-id", "3", "start"};
  const int result = proxy.init(nullptr, 6, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) return;
  auto connected = [&]() {
    return root.get_bus_node()->is_endpoint_available(3) && atapp::test_access::is_ready(connector, 7);
  };
  pump_apps_until(connected, std::chrono::seconds(8), root, proxy);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  for (auto id : {5u, 6u}) {
    delete_topology_peer(root, id);
  }
  atapp::test_access::set_sys_now(atapp::test_access::handle_info(connector, 6).lost_topology_timeout);
  root.tick();
  auto *old = root.get_endpoint(6);
  CASE_EXPECT_TRUE(old != nullptr && !old->has_connection_handle());
  if (!old) return;
  atapp::test_access::set_sys_now(old->get_gc_timepoint());
  root.tick();
  for (auto id : {5u, 6u}) {
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, id));
    CASE_EXPECT_TRUE(root.get_endpoint(id) == nullptr);
  }
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  CASE_EXPECT_EQ(current, root.get_endpoint("worker"));
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, 7));
}

CASE_TEST(atapp_topology_change, renamed_endpoint_releases_old_name) {
  atapp::app root;
  auto restore = gsl::finally([] { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool ready = setup_suspended_proxy(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto renamed = make_downstream_discovery(4, "renamed");
  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, renamed);
  CASE_EXPECT_TRUE(root.get_endpoint("downstream-4") == nullptr);
  CASE_EXPECT_EQ(root.get_endpoint(4), root.get_endpoint("renamed"));
  auto ep = root.mutable_endpoint(renamed);
  CASE_EXPECT_TRUE(ep != nullptr);
  if (ep == nullptr) {
    return;
  }
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  atapp::atapp_endpoint::weak_ptr_t observer = ep;
  atapp::test_access::set_sys_now(ep->get_next_pending_message_timeout());
  root.tick();
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  ep.reset();
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(4) == nullptr);
  CASE_EXPECT_TRUE(root.get_endpoint("renamed") == nullptr);
  CASE_EXPECT_TRUE(root.get_endpoint("downstream-4") == nullptr);
  CASE_EXPECT_TRUE(observer.expired());
}

CASE_TEST(atapp_topology_change, late_response_keeps_demoted_proxy_id) {
  atapp::app root;
  auto restore = gsl::finally([&] {
    root.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  const bool ready = setup_suspended_proxy(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto connector = root.get_atbus_connector();
  std::vector<uint64_t> responses;
  root.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg, int32_t err) {
        if (123 == msg.type) {
          CASE_EXPECT_EQ(0, err);
          CASE_EXPECT_EQ(2u, sender.direct_source_id);
          CASE_EXPECT_EQ(3u, sender.id);
          CASE_EXPECT_TRUE(sender.remote == nullptr);
          responses.push_back(msg.message_sequence);
        }
        return 0;
      });
  connector->on_receive_forward_response(2, 3, 123, 80, 0, {}, nullptr);
  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  connector->on_receive_forward_response(2, 3, 123, 81, 0, {}, nullptr);
  CASE_EXPECT_TRUE(responses == std::vector<uint64_t>({80, 81}));
}

CASE_TEST(atapp_topology_change, rebind_pending_branch_to_suspended_proxy) {
  atapp::app root;
  auto restore = gsl::finally([] { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool ready = setup_suspended_proxy(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 6, root.get_app_id());
  put_topology_peer(root, 5, 6);
  auto target = root.mutable_endpoint(make_downstream_discovery(5));
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) {
    return;
  }
  CASE_EXPECT_EQ(0, send_test_message(root, 5, "queued before rebind"));
  const auto deadline = target->get_next_pending_message_timeout();
  CASE_EXPECT_EQ(6u, atapp::test_access::proxy_bus_id(connector, 5));

  put_topology_peer(root, 5, 3);
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 5).dirty);
  advance_route(root);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 6));
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 5));
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 3).timer_handle.expired());
  root.remove_endpoint(4);
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  CASE_EXPECT_EQ(1u, target->get_pending_message_count());
  CASE_EXPECT_TRUE(deadline == target->get_next_pending_message_timeout());
  atapp::test_access::set_sys_now(deadline);
  root.tick();
  CASE_EXPECT_EQ(0u, target->get_pending_message_count());
  atapp::test_access::set_sys_now(target->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_FALSE(target->has_connection_handle());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, failed_first_enqueue_on_suspended_proxy) {
  atapp::app root;
  auto restore = gsl::finally([] { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool ready = setup_suspended_proxy(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 5, 3);
  const auto limit = root.get_origin_configure().bus().send_buffer_size();
  CASE_EXPECT_GT(limit, 0u);
  std::vector<unsigned char> data(static_cast<size_t>(limit) + 1, 'x');
  CASE_EXPECT_EQ(EN_ATBUS_ERR_BUFF_LIMIT, root.send_message(make_downstream_discovery(5), 101,
                                                            gsl::span<const unsigned char>{data.data(), data.size()}));
  auto *target = root.get_endpoint(5);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) {
    return;
  }
  CASE_EXPECT_EQ(0u, target->get_pending_message_count());
  atapp::test_access::set_sys_now(root.get_next_tick_time());
  root.tick();
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 5).attempts);
  const auto proxy = atapp::test_access::handle_info(connector, 3);
  CASE_EXPECT_TRUE(proxy.exists && proxy.timer_handle.expired());
  CASE_EXPECT_EQ(2u, proxy.proxy_for_count);

  // A valid send through the cached endpoint must bind again and refresh its route.
  CASE_EXPECT_EQ(0, send_test_message(root, 5, "retry"));
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 5));
  CASE_EXPECT_TRUE(root.get_endpoint(5) == target && target->get_pending_message_count() == 1);
  if (!wait_for_passive_proxy(root, 3)) {
    return;
  }
  root.remove_endpoint(5);
  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

static auto reset_route_case() {
  reset_topo_test_context();
  return gsl::finally([] { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
}

static bool init_route_peers(atapp::app &root, atapp::app &peer, bool publish_topology = true) {
  if (!init_passive_root(root, true)) {
    return false;
  }
  if (publish_topology) {
    put_topology_peer(root, 2, 0);
  }
  const auto conf = get_topo_test_conf_path("atapp_test_discovery_3.yaml");
  const char *args[] = {"peer", "-c", conf.c_str(), "-id", "2", "start"};
  return peer.init(nullptr, 6, args, nullptr) == 0;
}

static atapp::etcd_discovery_node::ptr_t register_route_address(atapp::app &root, atapp::app_id_t id,
                                                                const char *address) {
  auto discovery = make_downstream_discovery(id);
  auto info = discovery->get_discovery_info();
  info.set_hostname(atbus::node::get_hostname());
  info.set_listen(0, address);
  discovery->copy_from(info, atapp::etcd_data_version{}, 0);
  root.get_service_discovery_module()->get_global_discovery().add_node(discovery);
  return discovery;
}

CASE_TEST(atapp_topology_change, deleted_ids_do_not_accumulate) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  const bool ready = init_passive_root(root, true);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto co = root.get_atbus_connector();
  const auto &peers = root.get_service_discovery_module()->get_topology_info_set();
  const auto initial = peers.size();
  for (uint64_t id = 1000; id < 1128; ++id) {
    put_topology_peer(root, id, 0);
    put_topology_peer(root, 4, id);
    CASE_EXPECT_EQ(initial + 2, peers.size());
    delete_topology_peer(root, id);
    delete_topology_peer(root, id);
    // The bus keeps a placeholder for 4's parent. It cannot authorize a route.
    CASE_EXPECT_TRUE(root.get_topology_peer(id) != nullptr);
    CASE_EXPECT_EQ(initial + 1, peers.size());
    CASE_EXPECT_EQ(0u, peers.count(id));
    delete_topology_peer(root, 4);
    CASE_EXPECT_EQ(initial, peers.size());
    CASE_EXPECT_FALSE(access::has_handle(co, id));
  }
}

CASE_TEST(atapp_topology_change, empty_snapshot_blocks_passive_route_until_valid_put) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "snapshot");
  auto bus = root.get_bus_node();
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
  pump_apps_until([&] { return bus->is_endpoint_available(2); }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(2));
  if (!bus->is_endpoint_available(2)) {
    return;
  }
  auto passive = bus->get_endpoint(2)->watch();
  CASE_EXPECT_EQ(EN_ATBUS_ERR_ATNODE_NOT_FOUND, send_test_message(root, 2, "rejected"));
  CASE_EXPECT_TRUE(root.get_endpoint(2) == nullptr);
  auto ep = root.mutable_endpoint(register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str()));
  CASE_EXPECT_TRUE(ep && ep->get_ready_connection_handle() != nullptr);
  if (!ep) {
    return;
  }

  auto watch = access::topology_watch(root);
  atapp::etcd_response_header header{};
  header.revision = 2;
  atapp::etcd_watcher::response_t snapshot{};
  snapshot.snapshot = true;
  (*watch)(header, snapshot);
  const auto &peers = root.get_service_discovery_module()->get_topology_info_set();
  CASE_EXPECT_EQ(0u, peers.count(2));
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "queued"));
  const auto deadline = ep->get_next_pending_message_timeout();
  put_topology_peer(root, 2, 2);
  CASE_EXPECT_EQ(1u, peers.count(2));
  advance_route(root);
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(deadline, ep->get_next_pending_message_timeout());
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages.empty());

  put_topology_peer(root, 2, 0);
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count != 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(bus->get_endpoint(2) == passive.get());
  CASE_EXPECT_EQ(0u, access::handle_info(root.get_atbus_connector(), 2).attempts);
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"queued"});
}

CASE_TEST(atapp_topology_change, discovery_waits_for_first_topology_before_dial) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer, false);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "first topology");
  auto co = root.get_atbus_connector();
  auto discovery = register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());
  auto ep = root.mutable_endpoint(discovery);
  CASE_EXPECT_TRUE(ep != nullptr);
  if (!ep) {
    return;
  }
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "first"));
  advance_route(root);
  const auto before = access::resolutions(co);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "second"));
  CASE_EXPECT_EQ(before, access::resolutions(co));
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
  CASE_EXPECT_EQ(2u, ep->get_pending_message_count());
  put_topology_peer(root, 2, 0);
  put_topology_peer(root, 2, 0);
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_EQ(1u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"first", "second"}));
}

CASE_TEST(atapp_topology_change, passive_placeholder_waits_for_successful_topology_put) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer, false);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "passive");
  auto co = root.get_atbus_connector();
  auto bus = root.get_bus_node();
  put_topology_peer(root, 4, 2);
  CASE_EXPECT_TRUE(root.get_topology_peer(2) != nullptr);
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
  pump_apps_until([&] { return bus->is_endpoint_available(2); }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(2));
  if (!bus->is_endpoint_available(2)) {
    return;
  }
  auto passive = bus->get_endpoint(2)->watch();
  CASE_EXPECT_EQ(EN_ATBUS_ERR_ATNODE_NOT_FOUND, send_test_message(root, 2, "no discovery"));
  register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "queued"));
  advance_route(root);
  auto *ep = root.get_endpoint(2);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 1);
  // A cycle prevents the PUT from being applied, even though the registry already contains the ID.
  put_topology_peer(root, 2, 4);
  advance_route(root);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 1);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages.empty());
  put_topology_peer(root, 2, 0);
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count != 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(bus->get_endpoint(2) == passive.get());
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"queued"});
}

CASE_TEST(atapp_topology_change, topology_put_without_data_replaces_labels_and_process_info) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "peer");
  auto co = root.get_atbus_connector();
  auto *rule = access::mutable_topology(root).mutable_rule();
  atapp::protocol::atbus_topology_label_data zone;
  zone.add_value("east");
  rule->mutable_match_label()->emplace("zone", zone);
  co->reload();
  register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());

  auto update = atfw::util::memory::make_strong_rc<atapp::protocol::atapp_topology_info>();
  update->set_id(2);
  update->mutable_data()->mutable_label()->emplace("zone", "east");
  atapp::test_access::put_topology_peer(root, *update);
  auto hop = root.get_topology_peer(2);
  CASE_EXPECT_TRUE(hop != nullptr);
  if (!hop) {
    return;
  }
  CASE_EXPECT_EQ(1u, hop->get_topology_data().labels.size());

  // Removing the last label omits data entirely. The process identity is still part of the PUT.
  update->Clear();
  peer.pack(*update);
  update->clear_data();
  atapp::test_access::put_topology_peer(root, *update);
  const auto &data = hop->get_topology_data();
  CASE_EXPECT_TRUE(data.labels.empty());
  CASE_EXPECT_EQ(atbus::node::get_pid(), data.pid);
  CASE_EXPECT_EQ(atbus::node::get_hostname(), data.hostname);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "pending"));
  advance_route(root);
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);

  rule->clear_match_label();
  rule->set_require_same_process(true);
  co->reload();
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count != 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_EQ(1u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"pending"});
}

CASE_TEST(atapp_topology_change, enqueue_between_ticks_gets_full_timeout) {
  auto restore = reset_route_case();
  atapp::app root;
  const bool ready = init_passive_root(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_forward_response_callback(root, "sender");
  put_topology_peer(root, 4, root.get_app_id());
  register_route_address(root, 4, "shm://0x4");
  root.tick();
  const auto timeout = root.get_configure_message_timeout();
  atapp::test_access::set_sys_now(root.get_last_tick_time() + timeout + std::chrono::seconds(1));
  const auto enqueued = atapp::app::get_sys_now();
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "new"));
  auto *ep = root.get_endpoint(4);
  CASE_EXPECT_TRUE(ep != nullptr);
  if (ep == nullptr) {
    return;
  }
  const auto deadline = ep->get_next_pending_message_timeout();
  CASE_EXPECT_TRUE(deadline >= enqueued + timeout);
  root.tick();
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
  atapp::test_access::set_sys_now(deadline);
  root.tick();
  CASE_EXPECT_EQ(1, g_topo_test_ctx.forward_response_count);
  CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_topo_test_ctx.last_forward_response_error);
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
}

CASE_TEST(atapp_topology_change, idle_downstream_created_between_ticks_gets_full_gc_interval) {
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root, true));
  put_topology_peer(root, 4, root.get_app_id());
  auto discovery = register_route_address(root, 4, "ipv4://127.0.0.1:22003");
  root.tick();
  const auto gc = std::chrono::seconds(root.get_origin_configure().timer().endpoint_gc_timeout().seconds());
  atapp::test_access::set_sys_now(root.get_last_tick_time() + gc + std::chrono::seconds(1));
  const auto created = atapp::app::get_sys_now();
  auto ep = root.mutable_endpoint(discovery);
  CASE_EXPECT_TRUE(ep != nullptr);
  if (!ep) {
    return;
  }
  CASE_EXPECT_TRUE(ep->get_gc_timepoint() >= created + gc);
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(4) == ep.get() && ep->has_connection_handle());
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(root.get_atbus_connector(), 4).attempts);
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(4) == nullptr);
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
}

CASE_TEST(atapp_topology_change, first_dial_waits_for_bus_clock_after_tick_gap) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "peer");
  auto co = root.get_atbus_connector();
  auto bus = root.get_bus_node();
  root.tick();
  register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());
  put_topology_peer(root, 7, 0);
  auto idle = register_route_address(root, 7, "ipv4://:22007");
  access::set_sys_now(bus->get_timer_tick() + bus->get_conf().first_idle_timeout + std::chrono::seconds(1));
  peer.tick();
  CASE_EXPECT_TRUE(root.mutable_endpoint(idle) != nullptr);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "first"));
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "second"));
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_EQ(0u, access::handle_info(co, 7).attempts);
  CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
  root.tick();
  CASE_EXPECT_EQ(1u, access::handle_info(co, 7).attempts);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_EQ(1u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"first", "second"}));
}

CASE_TEST(atapp_topology_change, expired_endpoints_yield_after_sixteen_wakes) {
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root, true));
  int expired = 0;
  root.set_evt_on_forward_response(
      [&](atapp::app &owner, const atapp::app::message_sender_t &, const atapp::app::message_t &, int32_t error) {
        CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, error);
        if (expired == 0) {
          // Simulate an expensive callback without sleeping. Only a new clock sample sees the elapsed second.
          using clock_cache = atfw::util::time::time_utility;
          atapp::test_access::set_sys_now(owner.get_last_tick_time() + std::chrono::seconds(1));
          auto stale = clock_cache::sys_now() - std::chrono::seconds(1);
          clock_cache::update(&stale);
        }
        ++expired;
        return 0;
      });
  auto clear = gsl::finally([&] { root.set_evt_on_forward_response(nullptr); });
  root.tick();
  for (uint64_t id = 300; id < 333; ++id) {
    put_topology_peer(root, id, root.get_app_id());
    register_route_address(root, id, "shm://0x4");
    CASE_EXPECT_EQ(0, send_test_message(root, id, "queued"));
  }
  atapp::test_access::set_sys_now(atapp::app::get_sys_now() + root.get_configure_message_timeout() +
                                  std::chrono::seconds(2));
  root.tick();
  CASE_EXPECT_EQ(16, expired);
  root.tick();
  CASE_EXPECT_EQ(33, expired);
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
}

CASE_TEST(atapp_topology_change, disconnected_upstream_does_not_inherit_previous_proxy) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app sender, peer;
  auto upstream = std::make_unique<atapp::app>();
  const auto path = get_topo_test_conf_path("atapp_test_direct_1.yaml");
  const char *args[] = {"sender", "-c", path.c_str(), "start"};
  const bool ready = init_route_peers(*upstream, peer) && sender.init(nullptr, 4, args, nullptr) == 0;
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  const auto parent = upstream->get_app_id();
  auto bus = sender.get_bus_node();
  auto co = sender.get_atbus_connector();
  put_topology_peer(sender, parent, 0);
  put_topology_peer(sender, sender.get_app_id(), parent);
  put_topology_peer(sender, 2, 0);
  put_topology_peer(sender, 4, 2);
  auto connected = [&] {
    return bus->is_endpoint_available(parent) && upstream->get_bus_node()->is_endpoint_available(sender.get_app_id());
  };
  pump_apps_until(connected, std::chrono::seconds(3), sender, *upstream);
  CASE_EXPECT_TRUE(connected());
  register_route_address(sender, 4, "shm://0x4");
  CASE_EXPECT_EQ(0, send_test_message(sender, 4, "pending"));
  advance_route(sender);
  CASE_EXPECT_EQ(2u, access::proxy_bus_id(co, 4));
  CASE_EXPECT_EQ(0, upstream->get_bus_node()->disconnect(sender.get_app_id()));
  CASE_EXPECT_EQ(0, bus->remove_endpoint(parent));
  upstream.reset();

  // The new policy requires the local upstream even when the former proxy connects first.
  access::set_allow_direct(sender, false);
  advance_route(sender);
  CASE_EXPECT_EQ(parent, access::proxy_bus_id(co, 4));
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect(sender.get_origin_configure().bus().listen(0)));
  pump_apps_until([&] { return bus->is_endpoint_available(2); }, std::chrono::seconds(3), sender, peer);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(2));
  advance_route(sender);
  CASE_EXPECT_TRUE(bus->get_upstream_endpoint() == nullptr);
  CASE_EXPECT_EQ(parent, access::proxy_bus_id(co, 4));
  CASE_EXPECT_EQ(0u, access::handle_info(co, parent).attempts);
  CASE_EXPECT_EQ(1u, sender.get_endpoint(4)->get_pending_message_count());
  access::set_allow_direct(sender, true);
  advance_route(sender);
  CASE_EXPECT_EQ(2u, access::proxy_bus_id(co, 4));
  CASE_EXPECT_EQ(0u, sender.get_endpoint(4)->get_pending_message_count());
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
}

CASE_TEST(atapp_topology_change, pending_append_waits_for_deleted_proxy) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  const bool ready = init_passive_root(root, true);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto co = root.get_atbus_connector();
  put_topology_peer(root, 2, 0);
  put_topology_peer(root, 4, 2);
  register_route_address(root, 4, "shm://0x4");
  register_route_address(root, 2, "ipv4://:22002");
  delete_topology_peer(root, 2);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  advance_route(root);
  const auto before = access::resolutions(co);
  for (int i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "append"));
  }
  CASE_EXPECT_EQ(before, access::resolutions(co));
  CASE_EXPECT_EQ(2u, access::proxy_bus_id(co, 4));
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);

  // A PUT for the proxy releases the wait. A repeated PUT cannot bypass its cooldown.
  put_topology_peer(root, 2, 0);
  advance_route(root);
  const auto first = access::handle_info(co, 2);
  CASE_EXPECT_EQ(1u, first.attempts);
  put_topology_peer(root, 2, 0);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "after"));
  const auto after = access::handle_info(co, 2);
  CASE_EXPECT_EQ(first.attempts, after.attempts);
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, after.reconnect_next_timepoint);
  auto *ep = root.get_endpoint(4);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 130);
}

CASE_TEST(atapp_topology_change, deleted_proxy_releases_last_user_and_keeps_new_passive_connection) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "peer");
  auto co = root.get_atbus_connector();
  auto bus = root.get_bus_node();
  auto remote = peer.get_bus_node();
  register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());
  for (auto id : {4u, 6u}) {
    put_topology_peer(root, id, 2);
    CASE_EXPECT_TRUE(root.mutable_endpoint(register_route_address(root, id, "shm://0x4")) != nullptr);
  }
  auto connected = [&] { return bus->is_endpoint_available(2) && remote->is_endpoint_available(root.get_app_id()); };
  pump_apps_until(connected, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) {
    return;
  }
  CASE_EXPECT_EQ(2, root.get_origin_configure().bus().idle_proxy_timeout().seconds());
  reload_with_idle_proxy_timeout(root, "5s");
  delete_topology_peer(root, 2);
  const auto deleted = access::handle_info(co, 2);
  CASE_EXPECT_EQ(1u, deleted.attempts);
  CASE_EXPECT_EQ(2u, deleted.proxy_for_count);
  root.remove_endpoint(4);
  CASE_EXPECT_TRUE(connected());
  const auto detached = atapp::app::get_sys_now();
  root.remove_endpoint(6);
  CASE_EXPECT_TRUE(connected());
  const auto idle = access::handle_info(co, 2);
  CASE_EXPECT_TRUE(idle.exists && !idle.timer_handle.expired());
  CASE_EXPECT_EQ(0u, idle.proxy_for_count);
  CASE_EXPECT_TRUE(idle.pending_timer_timeout > atapp::app::get_sys_now());
  CASE_EXPECT_TRUE(idle.pending_timer_timeout < deleted.lost_topology_timeout);
  CASE_EXPECT_TRUE(idle.pending_timer_timeout == detached + std::chrono::seconds(5));
  // Reloading the default must not shorten an already scheduled grace period.
  CASE_EXPECT_EQ(0, root.reload());
  CASE_EXPECT_EQ(2, root.get_origin_configure().bus().idle_proxy_timeout().seconds());
  access::set_sys_now(detached + std::chrono::seconds(3));
  root.tick();
  CASE_EXPECT_TRUE(connected());
  CASE_EXPECT_EQ(1u, access::handle_info(co, 2).attempts);
  access::set_sys_now(idle.pending_timer_timeout + std::chrono::milliseconds(1));
  root.tick();
  CASE_EXPECT_TRUE(bus->get_endpoint(2) == nullptr);

  // The DELETE guard outlives the old connection. Its expiry must leave a later inbound connection alone.
  auto closed = [&] { return remote->get_endpoint(root.get_app_id()) == nullptr; };
  pump_apps_until(closed, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(closed());
  if (!closed()) {
    return;
  }
  CASE_EXPECT_EQ(0, remote->connect(root.get_origin_configure().bus().listen(0)));
  pump_apps_until(connected, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) {
    return;
  }
  auto passive = bus->get_endpoint(2)->watch();
  access::set_sys_now(deleted.lost_topology_timeout);
  root.tick();
  CASE_EXPECT_FALSE(access::has_handle(co, 2));
  CASE_EXPECT_TRUE(bus->get_endpoint(2) == passive.get() && connected());
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "reuse"));
  advance_route(root);
  CASE_EXPECT_EQ(1u, root.get_endpoint(2)->get_pending_message_count());
  put_topology_peer(root, 2, 0);
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count != 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"reuse"});
}

CASE_TEST(atapp_topology_change, deleted_proxy_keeps_inbound_connection_with_bound_user) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer, leaf;
  const bool initialized = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  const auto conf = get_topo_test_conf_path("atapp_test_downstream_1.yaml");
  const char *args[] = {"leaf", "-c", conf.c_str(), "-id", "4", "start"};
  const auto res = leaf.init(nullptr, 6, args, nullptr);
  CASE_EXPECT_EQ(0, res);
  if (res != 0) {
    return;
  }
  setup_receive_callback(leaf, "leaf");
  setup_forward_response_callback(root, "sender");
  for (auto *node : {&root, &peer, &leaf}) {
    put_topology_peer(*node, root.get_app_id(), 0);
    put_topology_peer(*node, 2, 0);
    put_topology_peer(*node, 4, 2);
  }
  auto co = root.get_atbus_connector();
  CASE_EXPECT_EQ(0, leaf.get_bus_node()->connect(peer.get_origin_configure().bus().listen(0)));
  auto linked = [&] {
    return peer.get_bus_node()->is_endpoint_available(4) && leaf.get_bus_node()->is_endpoint_available(2);
  };
  pump_apps_until(linked, std::chrono::seconds(3), peer, leaf);
  CASE_EXPECT_TRUE(linked());
  if (!linked()) {
    return;
  }
  register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());
  register_route_address(root, 4, "shm://0x4");
  delete_topology_peer(root, 2);
  CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(4)) != nullptr);
  const auto deadline = access::handle_info(co, 2).lost_topology_timeout;
  CASE_EXPECT_TRUE(deadline > atapp::app::get_sys_now());
  access::set_sys_now(deadline - std::chrono::seconds(1));
  root.tick();
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "before"));
  advance_route(root);
  const auto before = access::resolutions(co);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "second"));
  CASE_EXPECT_EQ(before, access::resolutions(co));
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
  auto bus = root.get_bus_node();
  pump_apps_until([&] { return bus->is_endpoint_available(2); }, std::chrono::seconds(3), root, peer, leaf);
  advance_route(root);
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_EQ(2u, root.get_endpoint(4)->get_pending_message_count());
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages.empty());
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);

  const auto bound = access::handle_info(co, 2);
  CASE_EXPECT_EQ(1u, bound.proxy_for_count);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(2));
  if (!bus->is_endpoint_available(2)) {
    return;
  }
  auto passive = bus->get_endpoint(2)->watch();
  // A repeated DELETE must not claim the connection that arrived during the grace period.
  delete_topology_peer(root, 2);
  // A rejected PUT reaches the watch cache, so the following DELETE also reaches the connector.
  put_topology_peer(root, 2, 4);
  delete_topology_peer(root, 2);
  CASE_EXPECT_EQ(bound.lost_topology_timeout, access::handle_info(co, 2).lost_topology_timeout);
  access::set_sys_now(bound.lost_topology_timeout + std::chrono::milliseconds(1));
  root.tick();
  CASE_EXPECT_FALSE(access::has_handle(co, 2));
  CASE_EXPECT_TRUE(bus->get_endpoint(2) == passive.get() && bus->is_endpoint_available(2));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "after"));
  advance_route(root);
  CASE_EXPECT_EQ(3u, root.get_endpoint(4)->get_pending_message_count());
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages.empty());
  put_topology_peer(root, 2, 0);
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 3; }, std::chrono::seconds(3), root, peer,
                  leaf);
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_EQ(2u, access::proxy_bus_id(co, 4));
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"before", "second", "after"}));
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);

  // This connection now predates the next DELETE and can be released after the idle interval.
  delete_topology_peer(root, 2);
  access::set_sys_now(access::handle_info(co, 2).lost_topology_timeout + std::chrono::milliseconds(1));
  root.tick();
  CASE_EXPECT_TRUE(bus->get_endpoint(2) == passive.get());
  access::set_sys_now(access::handle_info(co, 2).pending_timer_timeout + std::chrono::milliseconds(1));
  root.tick();
  CASE_EXPECT_FALSE(access::has_handle(co, 2));
  CASE_EXPECT_TRUE(bus->get_endpoint(2) == nullptr);
  CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
}

CASE_TEST(atapp_topology_change, pending_append_waits_for_missing_discovery) {
  auto restore = reset_route_case();
  atapp::app root;
  const bool ready = init_passive_root(root, true);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  put_topology_peer(root, 5, 0);
  put_topology_peer(root, 2, 5);
  put_topology_peer(root, 4, 2);
  register_route_address(root, 5, "ipv4://127.0.0.1:22005");
  register_route_address(root, 4, "shm://0x4");
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  auto connector = root.get_atbus_connector();
  const auto before = atapp::test_access::resolutions(connector);
  for (int i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "additional"));
  }
  CASE_EXPECT_EQ(before, atapp::test_access::resolutions(connector));
  CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
  auto *ep = root.get_endpoint(4);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 129);

  // A topology PUT can remove the missing candidate without a discovery update for it.
  put_topology_peer(root, 4, root.get_app_id());
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
  advance_route(root);
  CASE_EXPECT_FALSE(atapp::test_access::handle_info(connector, 4).dirty);
  CASE_EXPECT_EQ(0u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
  ep = root.get_endpoint(4);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 129);
}

CASE_TEST(atapp_topology_change, pending_append_waits_for_usable_ingress) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  const bool ready = init_passive_root(root, true);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 5, 0);
  put_topology_peer(root, 2, 5);
  put_topology_peer(root, 4, 2);
  register_route_address(root, 5, "shm://0x5");
  register_route_address(root, 2, "shm://0x2");
  register_route_address(root, 4, "shm://0x4");
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  const auto before = access::resolutions(connector);
  for (int i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "append"));
  }
  CASE_EXPECT_EQ(before, access::resolutions(connector));
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());

  // Only the middle candidate changes. Its first dial and cooldown are shared by the whole queue.
  auto route = register_route_address(root, 2, "ipv4://127.0.0.1:22003");
  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, route);
  advance_route(root);
  const auto first = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(2u, access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(1u, first.attempts);
  CASE_EXPECT_FALSE(access::has_handle(connector, 5));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "after"));
  const auto after = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(first.attempts, after.attempts);
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, after.reconnect_next_timepoint);
  const auto *ep = root.get_endpoint(4);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 130);
}

CASE_TEST(atapp_topology_change, detached_path_waits_for_topology_after_passive_connect) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer, leaf;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  const auto conf = get_topo_test_conf_path("atapp_test_downstream_1.yaml");
  const char *args[] = {"leaf", "-c", conf.c_str(), "-id", "4", "start"};
  const auto result = leaf.init(nullptr, 6, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) {
    return;
  }
  setup_receive_callback(leaf, "leaf");
  setup_forward_response_callback(root, "sender");
  for (auto *node : {&root, &peer, &leaf}) {
    put_topology_peer(*node, root.get_app_id(), 0);
    put_topology_peer(*node, 2, root.get_app_id());
    put_topology_peer(*node, 7, 2);
    put_topology_peer(*node, 4, 7);
  }
  auto connector = root.get_atbus_connector();
  auto ep = root.mutable_endpoint(register_route_address(root, 4, "ipv4://127.0.0.1:21801"));
  CASE_EXPECT_TRUE(ep != nullptr && access::proxy_bus_id(connector, 4) == 2);
  if (ep == nullptr) {
    return;
  }
  CASE_EXPECT_EQ(0, leaf.get_bus_node()->connect(peer.get_origin_configure().bus().listen(0)));
  auto linked = [&] {
    return peer.get_bus_node()->is_endpoint_available(4) && leaf.get_bus_node()->is_endpoint_available(2);
  };
  pump_apps_until(linked, std::chrono::seconds(3), peer, leaf);
  CASE_EXPECT_TRUE(linked());
  if (!linked()) {
    return;
  }

  // Only root loses 7. The old first hop can still forward to 4, but its path is no longer valid.
  delete_topology_peer(root, 7);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "queued"));
  advance_route(root);
  const auto before = access::resolutions(connector);
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
  auto connected = [&] {
    return root.get_bus_node()->is_endpoint_available(2) &&
           peer.get_bus_node()->is_endpoint_available(root.get_app_id());
  };
  pump_apps_until(connected, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) {
    return;
  }
  advance_route(root);
  CASE_EXPECT_FALSE(access::is_ready(connector, 4));
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "append"));
  CASE_EXPECT_EQ(2u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(before, access::resolutions(connector));

  put_topology_peer(root, 7, 2);
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(3), root, peer,
                  leaf);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"queued", "append"}));
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_direct_source_ids == std::vector<atapp::app_id_t>({2, 2}));
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 2).attempts);
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
}

CASE_TEST(atapp_topology_change, delete_survives_endpoint_recreation_until_put) {
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "topology restored");
  auto connector = root.get_atbus_connector();
  CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(2)) != nullptr);
  delete_topology_peer(root, 2);
  root.remove_endpoint(2);
  register_route_address(root, 2, "ipv4://127.0.0.1:22003");
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "after delete"));
  advance_route(root);
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 2).attempts);
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
  put_topology_peer(root, 2, 0);
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count != 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 2).attempts);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"after delete"});

  // A DELETE can also precede the first business handle. Only the handle expires.
  put_topology_peer(root, 8, 0);
  delete_topology_peer(root, 8);
  register_route_address(root, 8, "ipv4://127.0.0.1:22008");
  CASE_EXPECT_EQ(0, send_test_message(root, 8, "no topology"));
  auto waiting = atapp::test_access::handle_info(connector, 8);
  CASE_EXPECT_EQ(0u, waiting.attempts);
  root.remove_endpoint(8);
  atapp::test_access::set_sys_now(waiting.lost_topology_timeout + std::chrono::seconds(1));
  root.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 8));
  CASE_EXPECT_EQ(0, send_test_message(root, 8, "still deleted"));
  advance_route(root);
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 8).attempts);
  CASE_EXPECT_EQ(1u, root.get_endpoint(8)->get_pending_message_count());
}

CASE_TEST(atapp_topology_change, topology_put_rebinds_queue_after_expiry) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "restored");
  auto co = root.get_atbus_connector();
  put_topology_peer(root, 2, root.get_app_id());
  auto discovery = register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());
  auto ep = root.mutable_endpoint(discovery);
  CASE_EXPECT_TRUE(ep != nullptr);
  if (!ep) {
    return;
  }
  delete_topology_peer(root, 2);
  const auto deadline = access::handle_info(co, 2).lost_topology_timeout;
  CASE_EXPECT_TRUE(deadline > atapp::app::get_sys_now());
  access::set_sys_now(deadline - std::chrono::seconds(1));
  root.tick();
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "before expiry"));
  const auto timeout = ep->get_next_pending_message_timeout();
  access::set_sys_now(deadline + std::chrono::milliseconds(1));
  root.tick();
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(timeout, ep->get_next_pending_message_timeout());
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
  put_topology_peer(root, 2, 0);
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count != 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_EQ(1u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"before expiry"});
}

CASE_TEST(atapp_topology_change, topology_restore_keeps_passive_connection_without_business_handle) {
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "passive restore");
  delete_topology_peer(root, 2);
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect("ipv4://127.0.0.1:21703"));
  auto bus = root.get_bus_node();
  pump_apps_until([&] { return bus->is_endpoint_available(2); }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(2));
  // The legacy send-by-ID fallback has no discovery record and must respect the same DELETE.
  CASE_EXPECT_EQ(EN_ATBUS_ERR_ATNODE_NOT_FOUND, send_test_message(root, 2, "blocked"));
  put_topology_peer(root, 2, 0);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(2));
  register_route_address(root, 2, "ipv4://127.0.0.1:22003");
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "reuse"));
  pump_apps_until([] { return g_topo_test_ctx.received_message_count != 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"reuse"});
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(root.get_atbus_connector(), 2).attempts);
}

CASE_TEST(atapp_topology_change, patrol_ignores_idle_hint_after_unbind) {
  using patrol = atapp::endpoint_check_test;
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root));
  put_topology_peer(root, 3, root.get_app_id());
  auto ep = root.mutable_endpoint(make_downstream_discovery(3));
  auto co = root.get_atbus_connector();
  access::set_ready(co, 3);
  auto *handle = ep ? ep->get_ready_connection_handle() : nullptr;
  CASE_EXPECT_TRUE(handle != nullptr);
  if (handle == nullptr) {
    return;
  }
  access::set_unready(co, 3);
  handle->close();
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  patrol::lose_wakers(root);
  access::set_sys_now(ep->get_gc_timepoint());
  patrol::round(root);
  CASE_EXPECT_EQ(1u, patrol::endpoints(root));
  CASE_EXPECT_EQ(0u, patrol::wakers(root));
  patrol::round(root);
  CASE_EXPECT_EQ(0u, patrol::endpoints(root));
}

CASE_TEST(atapp_topology_change, patrol_recovers_idle_check_with_shared_proxy) {
  using patrol = atapp::endpoint_check_test;
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(setup_passive_proxy_chain(root));
  auto co = root.get_atbus_connector();
  auto ep = root.mutable_endpoint(make_downstream_discovery(2));
  CASE_EXPECT_TRUE(ep && ep->has_connection_handle());
  if (!ep) {
    return;
  }
  access::set_ready(co, 2);
  access::set_ready(co, 4);
  CASE_EXPECT_EQ(1u, access::handle_info(co, 2).proxy_for_count);
  auto *handle = ep->get_ready_connection_handle();
  CASE_EXPECT_TRUE(handle != nullptr);
  if (handle == nullptr) {
    return;
  }
  // Simulate a missing idle notification while the physical record has another user.
  handle->set_unready();
  patrol::lose_wakers(root);
  patrol::round(root);
  CASE_EXPECT_TRUE(ep->has_connection_handle());
  access::set_sys_now(ep->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  CASE_EXPECT_EQ(1u, access::handle_info(co, 2).proxy_for_count);
}

CASE_TEST(atapp_topology_change, pending_append_rechecks_mismatched_bus_channel) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer, proxy;
  if (!init_route_peers(root, peer)) {
    CASE_EXPECT_TRUE(false);
    return;
  }
  const auto conf = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  const char *args[] = {"alt", "-c", conf.c_str(), "-id", "5", "start"};
  if (proxy.init(nullptr, 6, args, nullptr) != 0) {
    CASE_EXPECT_TRUE(false);
    return;
  }
  auto co = root.get_atbus_connector();
  auto bus = root.get_bus_node();
  // Only 5 satisfies the local policy, but the bus initially prefers the direct connection to 2.
  auto put = [&](uint64_t id, uint64_t up, const char *zone) {
    auto update = atfw::util::memory::make_strong_rc<atapp::protocol::atapp_topology_info>();
    update->set_id(id);
    update->set_upstream_id(up);
    update->mutable_data()->mutable_label()->emplace("zone", zone);
    atapp::test_access::put_topology_peer(root, *update);
  };
  put(5, 0, "east");
  put(2, 5, "west");
  put(4, 2, "east");
  atapp::protocol::atbus_topology_label_data zone;
  zone.add_value("east");
  access::mutable_topology(root).mutable_rule()->mutable_match_label()->emplace("zone", zone);
  co->reload();
  register_route_address(root, 4, "shm://0x4");
  register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());
  register_route_address(root, 5, proxy.get_origin_configure().bus().listen(0).c_str());
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
  auto connected = [&] { return bus->is_endpoint_available(2); };
  pump_apps_until(connected, std::chrono::seconds(2), root, peer);
  CASE_EXPECT_TRUE(connected());
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "queued"));
  auto via5 = [&] { return bus->is_endpoint_available(5); };
  pump_apps_until(via5, std::chrono::seconds(2), root, proxy, peer);
  CASE_EXPECT_TRUE(via5());
  advance_route(root);
  CASE_EXPECT_EQ(5u, access::proxy_bus_id(co, 4));
  CASE_EXPECT_FALSE(access::is_ready(co, 4));
  atbus::endpoint *actual = nullptr;
  CASE_EXPECT_EQ(0, bus->get_peer_channel(4, &atbus::endpoint::get_data_connection, &actual, nullptr, nullptr));
  CASE_EXPECT_TRUE(actual != nullptr && actual->get_id() == 2);
  const auto before = access::resolutions(co);
  for (int i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "append"));
  }
  CASE_EXPECT_EQ(before, access::resolutions(co));
  CASE_EXPECT_FALSE(access::is_ready(co, 4));
  CASE_EXPECT_EQ(0, bus->disconnect(2));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "switch"));
  CASE_EXPECT_TRUE(access::is_ready(co, 4));
  CASE_EXPECT_EQ(1u, access::handle_info(co, 5).attempts);
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
  auto *ep = root.get_endpoint(4);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 130);
}

CASE_TEST(atapp_topology_change, pending_append_retries_reserved_address_after_expiry) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root, true));
  auto co = root.get_atbus_connector();
  auto bus = root.get_bus_node();
  root.tick();
  const auto lifetime = bus->get_conf().first_idle_timeout;
  access::set_message_timeout(root, std::chrono::duration_cast<std::chrono::seconds>(lifetime).count() + 10);
  put_topology_peer(root, 2, 0);
  put_topology_peer(root, 4, 2);
  register_route_address(root, 2, "ipv4://:22002");
  register_route_address(root, 4, "shm://0x4");
  const auto expires = bus->get_timer_tick() + lifetime;
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  const auto first = access::handle_info(co, 2);
  CASE_EXPECT_EQ(1u, first.attempts);
  CASE_EXPECT_FALSE(first.dialing);
  access::set_sys_now(first.reconnect_next_timepoint);
  root.tick();
  const auto before = access::resolutions(co);
  for (int i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "append"));
  }
  CASE_EXPECT_EQ(before, access::resolutions(co));
  const auto waiting = access::handle_info(co, 2);
  CASE_EXPECT_EQ(first.attempts, waiting.attempts);
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, waiting.reconnect_next_timepoint);
  // The watcher ignores an identical PUT. A changed process identity must still invalidate this route.
  put_topology_peer(root, 4, 2);
  CASE_EXPECT_FALSE(access::handle_info(co, 4).dirty);
  atapp::protocol::atapp_topology_info changed;
  changed.set_id(4);
  changed.set_upstream_id(2);
  changed.set_pid(atbus::node::get_pid());
  access::put_topology_peer(root, changed);
  CASE_EXPECT_TRUE(access::handle_info(co, 4).dirty);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "changed"));
  CASE_EXPECT_EQ(before + 1, access::resolutions(co));
  CASE_EXPECT_EQ(first.attempts, access::handle_info(co, 2).attempts);
  // Without any further PUT or enqueue, the queue must retry once the reservation expires.
  access::set_sys_now(expires + std::chrono::milliseconds(1));
  root.tick();
  const auto retried = access::handle_info(co, 2);
  CASE_EXPECT_EQ(2u, retried.attempts);
  CASE_EXPECT_EQ(first.reconnect_retry_times + 1, retried.reconnect_retry_times);
  CASE_EXPECT_EQ(0u, access::handle_info(co, 4).attempts);
}

CASE_TEST(atapp_topology_change, pending_append_reuses_waker_capped_by_timeout) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root, true));
  auto connector = root.get_atbus_connector();
  root.tick();
  access::set_message_timeout(root, 3);
  put_topology_peer(root, 2, 0);
  put_topology_peer(root, 4, 2);
  register_route_address(root, 2, "ipv4://:22002");
  register_route_address(root, 4, "shm://0x4");
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  const auto first = access::handle_info(connector, 2);
  access::set_sys_now(first.reconnect_next_timepoint);
  root.tick();
  // The reservation is still held. The head expires before the next retry interval.
  const auto before = access::resolutions(connector);
  for (int i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "append"));
  }
  CASE_EXPECT_EQ(before, access::resolutions(connector));
  CASE_EXPECT_EQ(1u, access::handle_info(connector, 2).attempts);
  put_topology_peer(root, 4, root.get_app_id());
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "moved"));
  CASE_EXPECT_EQ(before + 1, access::resolutions(connector));
  CASE_EXPECT_EQ(0u, access::proxy_bus_id(connector, 4));
}

CASE_TEST(atapp_topology_change, synchronous_failure_does_not_block_corrected_address) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "address repaired");
  auto discovery = register_route_address(root, 2, "ipv4://:22002");
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "queued"));
  auto connector = root.get_atbus_connector();
  const auto first = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(1u, first.attempts);
  CASE_EXPECT_FALSE(first.dialing);
  access::set_sys_now(first.reconnect_next_timepoint);
  root.tick();
  const auto merged = access::handle_info(connector, 2);
  CASE_EXPECT_FALSE(merged.dialing);
  CASE_EXPECT_EQ(first.attempts, merged.attempts);
  CASE_EXPECT_EQ(first.reconnect_retry_times, merged.reconnect_retry_times);
  CASE_EXPECT_TRUE(first.reconnect_next_timepoint == merged.reconnect_next_timepoint);

  auto info = discovery->get_discovery_info();
  info.set_listen(0, "ipv4://127.0.0.1:22003");
  discovery->copy_from(info, atapp::etcd_data_version{}, 0);
  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, discovery);
  advance_route(root);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count != 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_EQ(2u, access::handle_info(connector, 2).attempts);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"queued"});
  root.remove_endpoint(2);
  CASE_EXPECT_FALSE(access::has_handle(connector, 2));
}

CASE_TEST(atapp_topology_change, close_releases_only_its_address_without_invalid_callback) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  const bool initialized = init_passive_root(root, true);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }

  auto bus = root.get_bus_node();
  auto co = root.get_atbus_connector();
  auto invalid = bus->get_on_invalid_connection_handle();
  auto callbacks = gsl::finally([&] { bus->set_on_invalid_connection_handle(invalid); });
  bus->set_on_invalid_connection_handle(nullptr);

  // Let node::connect reuse two pending connections so we can close one before either handshake completes.
  auto first = atbus::connection::create(bus.get(), "ipv4://127.0.0.1:22002", false);
  auto other = atbus::connection::create(bus.get(), "ipv4://127.0.0.1:22004", false);
  CASE_EXPECT_TRUE(first && other);
  if (!first || !other) {
    return;
  }
  put_topology_peer(root, 2, 0);
  put_topology_peer(root, 4, 0);
  register_route_address(root, 2, first->get_origin_address().c_str());
  register_route_address(root, 4, other->get_origin_address().c_str());
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "first"));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "other"));
  const auto before = access::handle_info(co, 2);
  CASE_EXPECT_TRUE(before.dialing && access::handle_info(co, 4).dialing);
  CASE_EXPECT_EQ(2u, bus->get_connection_timer_size());

  first->reset();
  CASE_EXPECT_FALSE(access::handle_info(co, 2).dialing);
  advance_route(root);
  const auto after = access::handle_info(co, 2);
  CASE_EXPECT_EQ(before.reconnect_next_timepoint, after.reconnect_next_timepoint);
  CASE_EXPECT_EQ(before.reconnect_retry_times, after.reconnect_retry_times);
  CASE_EXPECT_EQ(1u, after.attempts);
  CASE_EXPECT_TRUE(access::handle_info(co, 4).dialing);
  CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
}

static void check_old_close_preserves_new_handshake(const char *address) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  CASE_EXPECT_TRUE(init_route_peers(root, peer));
  setup_receive_callback(peer, "reconnect");
  setup_forward_response_callback(root, "sender");
  auto bus = root.get_bus_node();
  CASE_EXPECT_TRUE(static_cast<bool>(bus->get_on_new_connection_handle()));
  CASE_EXPECT_TRUE(static_cast<bool>(bus->get_on_close_connection_handle()));
  auto co = root.get_atbus_connector();
  auto discovery = register_route_address(root, 2, address);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "before"));
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(2), root, peer);
  CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);

  // Reconnect before the old connection's delayed close. Leave the peer stopped during the new handshake.
  auto info = discovery->get_discovery_info();
  info.add_listen("atcp://127.0.0.1:22003");
  discovery->copy_from(info, atapp::etcd_data_version{}, 0);
  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, discovery);
  CASE_EXPECT_EQ(0, bus->disconnect(2));
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "after"));
  const auto first = access::handle_info(co, 2);
  CASE_EXPECT_TRUE(first.dialing);
  advance_route(root);
  CASE_EXPECT_TRUE(access::handle_info(co, 2).dialing);
  access::set_sys_now(first.reconnect_next_timepoint + std::chrono::milliseconds(1));
  root.tick();
  CASE_EXPECT_EQ(first.attempts, access::handle_info(co, 2).attempts);
  CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
  const auto *target = root.get_endpoint(2);
  CASE_EXPECT_TRUE(target != nullptr && target->get_pending_message_count() == 1);
}

CASE_TEST(atapp_topology_change, old_close_preserves_new_handshake) {
  check_old_close_preserves_new_handshake("ipv4://127.0.0.1:22003");
}

CASE_TEST(atapp_topology_change, old_wildcard_close_preserves_new_handshake) {
  check_old_close_preserves_new_handshake("ipv4://0.0.0.0:22003");
}

CASE_TEST(atapp_topology_change, wildcard_address_releases_dial_on_registration) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  CASE_EXPECT_TRUE(init_route_peers(root, peer));
  setup_receive_callback(peer, "wildcard");
  setup_forward_response_callback(root, "check");
  const auto co = root.get_atbus_connector();
  auto bus = root.get_bus_node();
  register_route_address(root, 2, "ipv4://0.0.0.0:22003");
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "before"));
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(2), root, peer);
  CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);
  CASE_EXPECT_TRUE(bus->get_endpoint(2) != nullptr);
  CASE_EXPECT_FALSE(access::handle_info(co, 2).dialing);
  CASE_EXPECT_EQ(0, bus->disconnect(2));
  pump_apps_until([&] { return !bus->get_endpoint(2) && !peer.get_bus_node()->get_endpoint(root.get_app_id()); },
                  std::chrono::seconds(2), root, peer);
  CASE_EXPECT_TRUE(!bus->get_endpoint(2));
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "after"));
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(1), root, peer);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"before", "after"}));
  root.remove_endpoint(2);
  CASE_EXPECT_FALSE(access::has_handle(co, 2));
}

CASE_TEST(atapp_topology_change, missing_dial_callbacks_expire_address_and_idle_handle) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root, true));
  put_topology_peer(root, 2, 0);
  auto bus = root.get_bus_node();
  auto connector = root.get_atbus_connector();
  auto invalid = bus->get_on_invalid_connection_handle();
  auto close = bus->get_on_close_connection_handle();
  auto callbacks = gsl::finally([&] {
    bus->set_on_invalid_connection_handle(invalid);
    bus->set_on_close_connection_handle(close);
  });
  bus->set_on_invalid_connection_handle(nullptr);
  bus->set_on_close_connection_handle(nullptr);
  auto discovery = register_route_address(root, 2, "ipv4://127.0.0.1:22003");
  root.mutable_endpoint(discovery);
  const auto first = access::handle_info(connector, 2);
  CASE_EXPECT_TRUE(first.dialing);
  // A cooldown can expire while the same physical handshake is still pending.
  const auto timeout = bus->get_timer_tick() + bus->get_conf().first_idle_timeout;
  root.remove_endpoint(2);
  access::set_sys_now(first.reconnect_next_timepoint);
  root.tick();
  CASE_EXPECT_TRUE(access::handle_info(connector, 2).dialing);
  access::set_sys_now(timeout + std::chrono::milliseconds(1));
  root.tick();
  CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
  CASE_EXPECT_FALSE(access::has_handle(connector, 2));
  root.mutable_endpoint(discovery);
  CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
  CASE_EXPECT_TRUE(access::handle_info(connector, 2).dialing);
}

CASE_TEST(atapp_topology_change, sibling_waits_for_bus_upstream_after_disconnect) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app up, root;
  CASE_EXPECT_TRUE(init_passive_root(up, true));
  auto path = get_topo_test_conf_path("atapp_test_direct_1.yaml");
  const char *args[] = {"root", "-c", path.c_str(), "start"};
  CASE_EXPECT_EQ(0, root.init(nullptr, 4, args, nullptr));
  auto bus = root.get_bus_node();
  auto remote = up.get_bus_node();
  auto id = up.get_app_id();
  auto me = root.get_app_id();
  auto ok = [&] {
    return bus->is_endpoint_available(id) && remote->is_endpoint_available(me) && bus->get_connection_timer_size() == 0;
  };
  pump_apps_until(ok, std::chrono::seconds(3), root, up);
  CASE_EXPECT_TRUE(ok());
  if (!ok()) {
    return;
  }
  put_topology_peer(root, 7, 0);
  put_topology_peer(root, id, 7);
  put_topology_peer(root, me, id);
  put_topology_peer(root, 4, id);
  register_route_address(root, 4, "shm://0x4");
  register_route_address(root, id, "atcp://127.0.0.1:21703");
  register_route_address(root, 7, "ipv4://127.0.0.1:22003");
  CASE_EXPECT_TRUE(atbus::topology_relation_type::kSameUpstreamPeer == bus->get_topology_relation(4, nullptr));
  auto co = root.get_atbus_connector();
  root.tick();
  CASE_EXPECT_EQ(0, remote->disconnect(me));
  CASE_EXPECT_EQ(0, bus->remove_endpoint(id));
  CASE_EXPECT_TRUE(bus->get_upstream_endpoint() == nullptr);
  auto before = bus->get_connection_timer_size();
  for (auto target : {id, static_cast<atbus::bus_id_t>(7)}) {
    CASE_EXPECT_EQ(0, send_test_message(root, target, "upstream"));
    const auto routes = access::resolutions(co);
    for (int i = 0; i < 16; ++i) {
      CASE_EXPECT_EQ(0, send_test_message(root, target, "append"));
    }
    CASE_EXPECT_EQ(routes, access::resolutions(co));
    CASE_EXPECT_EQ(0u, access::handle_info(co, target).attempts);
  }
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "sibling"));
  CASE_EXPECT_EQ(0u, access::handle_info(co, id).attempts);
  CASE_EXPECT_EQ(before, bus->get_connection_timer_size());
  CASE_EXPECT_EQ(id, access::proxy_bus_id(co, 4));

  // A simplex parent must not turn its own upstream into a business dial target.
  register_route_address(root, id, "shm://0x5");
  put_topology_peer(root, 6, id);
  register_route_address(root, 6, "shm://0x6");
  CASE_EXPECT_EQ(0, send_test_message(root, 6, "other"));
  CASE_EXPECT_EQ(id, access::proxy_bus_id(co, 6));
  put_topology_peer(root, 8, 7);
  register_route_address(root, 8, "shm://0x8");
  CASE_EXPECT_EQ(0, send_test_message(root, 8, "other branch"));
  CASE_EXPECT_EQ(id, access::proxy_bus_id(co, 8));
  CASE_EXPECT_EQ(0u, access::handle_info(co, 7).attempts);
  CASE_EXPECT_EQ(before, bus->get_connection_timer_size());
}

CASE_TEST(atapp_topology_change, queued_retry_rechecks_unbound_policy_after_reload) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  CASE_EXPECT_TRUE(init_route_peers(root, peer));
  access::set_allow_direct(root, false);
  setup_receive_callback(peer, "reload");
  setup_forward_response_callback(root, "reload");
  register_route_address(root, 2, "ipv4://127.0.0.1:22003");
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "queued"));
  // Keep the old policy for a full retry. No discovery or topology event accompanies the reload.
  access::set_sys_now(atapp::app::get_sys_now() + std::chrono::seconds(2));
  root.tick();
  auto *ep = root.get_endpoint(2);
  CASE_EXPECT_TRUE(ep && !ep->has_connection_handle() && ep->get_pending_message_count() == 1);
  access::set_allow_direct(root, true);
  CASE_EXPECT_FALSE(access::has_handle(root.get_atbus_connector(), 2));
  access::set_sys_now(atapp::app::get_sys_now() + std::chrono::seconds(2));
  root.tick();
  CASE_EXPECT_EQ(1u, access::handle_info(root.get_atbus_connector(), 2).attempts);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(2), root, peer);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"queued"});
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
}

static void check_ingress_rotation(bool append_during_backoff) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  CASE_EXPECT_TRUE(init_route_peers(root, peer));
  auto co = root.get_atbus_connector();
  setup_forward_response_callback(root, "multiple");
  setup_receive_callback(peer, "multiple");
  auto d = register_route_address(root, 2, "ipv4://:22002");
  auto add_ingress = [&] {
    auto info = d->get_discovery_info();
    info.add_listen("ipv4://127.0.0.1:22003");
    d->copy_from(info, atapp::etcd_data_version(), 0);
    root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, d);
    CASE_EXPECT_EQ(2, d->get_ingress_size());
  };
  if (!append_during_backoff) {
    add_ingress();
  }
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "first"));
  const auto first = access::handle_info(co, 2);
  CASE_EXPECT_EQ(1u, first.attempts);
  CASE_EXPECT_FALSE(first.dialing);
  if (append_during_backoff) {
    add_ingress();
  }
  put_topology_peer(root, 2, 0);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "second"));
  const auto waiting = access::handle_info(co, 2);
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, waiting.reconnect_next_timepoint);
  CASE_EXPECT_EQ(first.attempts, waiting.attempts);
  access::set_sys_now(first.reconnect_next_timepoint + std::chrono::milliseconds(1));
  root.tick();
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(2), root, peer);
  CASE_EXPECT_EQ(2u, access::handle_info(co, 2).attempts);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"first", "second"}));
}

CASE_TEST(atapp_topology_change, retry_rotates_ingress_only_after_an_attempt) { check_ingress_rotation(false); }

CASE_TEST(atapp_topology_change, appended_ingress_skips_reserved_address) { check_ingress_rotation(true); }

CASE_TEST(atapp_topology_change, topology_put_keeps_shared_retry_deadline) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root, true));
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 7, 0);
  put_topology_peer(root, 2, 0);
  register_route_address(root, 2, "ipv4://:22002");
  for (uint64_t id = 100; id < 164; ++id) {
    put_topology_peer(root, id, 2);
    register_route_address(root, id, "shm://0x4");
    CASE_EXPECT_EQ(0, send_test_message(root, id, "pending"));
  }
  advance_route(root);
  const auto first = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(64u, first.proxy_for_count);
  CASE_EXPECT_EQ(1u, first.attempts);
  const auto before = access::resolutions(connector);
  put_topology_peer(root, 2, 7);
  const auto visits = access::proxy_visits(connector);
  advance_route(root);
  const auto waiting = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(before, access::resolutions(connector));
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, waiting.reconnect_next_timepoint);
  CASE_EXPECT_EQ(first.reconnect_retry_times, waiting.reconnect_retry_times);
  CASE_EXPECT_EQ(first.attempts, waiting.attempts);
  access::set_sys_now(first.reconnect_next_timepoint);
  root.tick();
  CASE_EXPECT_EQ(visits, access::proxy_visits(connector));
  CASE_EXPECT_EQ(64u, access::handle_info(connector, 2).proxy_for_count);
}

CASE_TEST(atapp_topology_change, reload_waits_for_topology_put_but_wakes_on_local_policy_change) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "peer");
  setup_forward_response_callback(root, "sender");
  auto co = root.get_atbus_connector();
  auto &topology = access::mutable_topology(root);
  atapp::protocol::atbus_topology_label_data zone;
  zone.add_value("east");
  topology.mutable_rule()->mutable_match_label()->emplace("zone", zone);
  co->reload();
  register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "queued"));
  advance_route(root);
  const auto visits = access::route_visits(co);
  const auto before = access::resolutions(co);

  // Changing our own published label does not relax the rule for peer 2.
  topology.mutable_data()->mutable_label()->emplace("zone", "east");
  co->reload();
  CASE_EXPECT_EQ(visits, access::route_visits(co));
  CASE_EXPECT_FALSE(access::handle_info(co, 2).dirty);
  CASE_EXPECT_FALSE(atapp::endpoint_check_test::wakes_next_tick(root));
  advance_route(root);
  CASE_EXPECT_EQ(before, access::resolutions(co));

  auto update = atfw::util::memory::make_strong_rc<atapp::protocol::atapp_topology_info>();
  root.pack(*update);
  CASE_EXPECT_EQ(1, update->data().label_size());
  atapp::test_access::put_topology_peer(root, *update);
  CASE_EXPECT_TRUE(access::handle_info(co, 2).dirty);
  advance_route(root);
  CASE_EXPECT_EQ(before + 1, access::resolutions(co));
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);

  // The local policy is never published. The pending message must resume without another PUT or send.
  topology.mutable_rule()->clear_match_label();
  co->reload();
  CASE_EXPECT_TRUE(access::handle_info(co, 2).dirty);
  CASE_EXPECT_EQ(0u, access::handle_info(co, 2).attempts);
  advance_route(root);
  CASE_EXPECT_EQ(1u, access::handle_info(co, 2).attempts);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(2), root, peer);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"queued"});
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
}

CASE_TEST(atapp_topology_change, reload_preserves_clean_routes_and_retry) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root, true));
  auto co = root.get_atbus_connector();
  put_topology_peer(root, 2, 0);
  register_route_address(root, 2, "ipv4://:22002");
  for (uint64_t i = 100; i < 164; ++i) {
    put_topology_peer(root, i, 2);
    register_route_address(root, i, "shm://0x4");
    CASE_EXPECT_EQ(0, send_test_message(root, i, "pending"));
  }
  advance_route(root);
  const auto before = access::resolutions(co);
  const auto first = access::handle_info(co, 2);
  CASE_EXPECT_EQ(1u, first.attempts);
  CASE_EXPECT_EQ(0, root.reload());
  CASE_EXPECT_FALSE(access::handle_info(co, 100).dirty);
  advance_route(root);
  CASE_EXPECT_EQ(before, access::resolutions(co));
  // A simultaneous label change must not mask a local policy change or restart the shared cooldown.
  access::mutable_topology(root).mutable_data()->mutable_label()->emplace("zone", "east");
  access::set_allow_direct(root, false);
  CASE_EXPECT_TRUE(access::handle_info(co, 100).dirty);
  advance_route(root);
  CASE_EXPECT_EQ(before, access::resolutions(co));
  const auto after = access::handle_info(co, 2);
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, after.reconnect_next_timepoint);
  CASE_EXPECT_EQ(first.reconnect_retry_times, after.reconnect_retry_times);
  CASE_EXPECT_EQ(first.attempts, after.attempts);

  // Only metadata used by gateway matching should invalidate the refreshed route.
  CASE_EXPECT_EQ(0, send_test_message(root, 100, "append"));
  CASE_EXPECT_FALSE(access::handle_info(co, 100).dirty);
  root.set_metadata_name("unrelated");
  co->reload();
  CASE_EXPECT_FALSE(access::handle_info(co, 100).dirty);
  root.set_metadata_label("zone", "green");
  co->reload();
  CASE_EXPECT_TRUE(access::handle_info(co, 100).dirty);
}

CASE_TEST(atapp_topology_change, stagger_bound_queues_after_ancestor_put) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root));
  auto co = root.get_atbus_connector();
  put_topology_peer(root, 5, root.get_app_id());
  put_topology_peer(root, 7, root.get_app_id());
  for (uint64_t i = 100; i < 164; ++i) {
    put_topology_peer(root, i, 5);
    register_route_address(root, i, "ipv4://127.0.0.1:21801");
    CASE_EXPECT_EQ(0, send_test_message(root, i, "pending"));
  }
  advance_route(root);
  const auto before = access::resolutions(co);
  put_topology_peer(root, 5, 7);
  put_topology_peer(root, 5, 7);
  CASE_EXPECT_EQ(before, access::resolutions(co));
  advance_route(root);
  CASE_EXPECT_LT(access::resolutions(co) - before, 64u);
  finish_staggered_routes(root);
  CASE_EXPECT_EQ(64u, access::handle_info(co, 7).proxy_for_count);
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
}

CASE_TEST(atapp_topology_change, passive_append_checks_only_first_hop_until_changed) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root, true));
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 5, root.get_app_id());
  put_topology_peer(root, 7, root.get_app_id());
  put_topology_peer(root, 4, 5);
  register_route_address(root, 4, "ipv4://127.0.0.1:22003");
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "queued"));
  const auto before = access::resolutions(connector);
  for (int i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "append"));
  }
  CASE_EXPECT_EQ(before, access::resolutions(connector));
  put_before_connector_notification(root, 4, 7);
  CASE_EXPECT_FALSE(access::handle_info(connector, 4).dirty);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "moved"));
  CASE_EXPECT_EQ(7u, access::proxy_bus_id(connector, 4));
  put_topology_peer(root, 4, 5);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "dirty"));
  CASE_EXPECT_EQ(5u, access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
}

CASE_TEST(atapp_topology_change, cooldown_cleanup_keeps_new_passive_connection) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto connector = root.get_atbus_connector();
  auto discovery = register_route_address(root, 2, "ipv4://:22002");
  CASE_EXPECT_TRUE(root.mutable_endpoint(discovery) != nullptr);
  const auto failed = access::handle_info(connector, 2);
  CASE_EXPECT_TRUE(!failed.dialing && failed.attempts == 1);
  root.remove_endpoint(2);
  const auto cooling = access::handle_info(connector, 2);
  CASE_EXPECT_TRUE(!cooling.active && !cooling.timer_handle.expired());
  CASE_EXPECT_EQ(failed.reconnect_next_timepoint, cooling.reconnect_next_timepoint);

  auto bus = root.get_bus_node();
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect("ipv4://127.0.0.1:21703"));
  pump_apps_until(
      [&] { return bus->is_endpoint_available(2) && peer.get_bus_node()->is_endpoint_available(root.get_app_id()); },
      std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(2));
  if (!bus->is_endpoint_available(2)) {
    return;
  }
  const auto passive = bus->get_endpoint(2)->watch();
  CASE_EXPECT_LT(atapp::app::get_sys_now(), failed.reconnect_next_timepoint);
  access::set_sys_now(failed.reconnect_next_timepoint + std::chrono::milliseconds(200));
  root.tick();
  CASE_EXPECT_TRUE(cooling.timer_handle.expired());
  CASE_EXPECT_FALSE(access::has_handle(connector, 2));
  CASE_EXPECT_TRUE(bus->get_endpoint(2) == passive.get() && bus->is_endpoint_available(2));

  setup_receive_callback(peer, "passive during cooldown");
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "reuse"));
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 2).attempts);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"reuse"});
}

CASE_TEST(atapp_topology_change, unbound_leaf_recovers_after_ancestor_put) {
  auto restore = reset_route_case();
  atapp::app root, middle, leaf;
  const bool ready = init_passive_root(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_forward_response_callback(root, "ancestor");
  put_topology_peer(root, 5, 0);
  put_topology_peer(root, 4, 5);
  register_route_address(root, 4, "ipv4://127.0.0.1:21801");
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "second"));
  advance_route(root);
  auto *ep = root.get_endpoint(4);
  CASE_EXPECT_TRUE(ep != nullptr && !ep->has_connection_handle() && ep->get_pending_message_count() == 2);

  // Only the ancestor moves. The leaf receives neither a new PUT nor another send.
  put_topology_peer(root, 5, root.get_app_id());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(root.get_atbus_connector(), 4));
  const auto middle_conf = get_topo_test_conf_path("atapp_test_discovery_3.yaml");
  const char *middle_args[] = {"middle", "-c", middle_conf.c_str(), "-id", "5", "start"};
  const auto leaf_conf = get_topo_test_conf_path("atapp_test_downstream_1.yaml");
  const char *leaf_args[] = {"leaf", "-c", leaf_conf.c_str(), "-id", "4", "start"};
  const auto mid_result = middle.init(nullptr, 6, middle_args, nullptr);
  const auto leaf_result = leaf.init(nullptr, 6, leaf_args, nullptr);
  CASE_EXPECT_EQ(0, mid_result);
  CASE_EXPECT_EQ(0, leaf_result);
  if (mid_result != 0 || leaf_result != 0) {
    return;
  }
  setup_receive_callback(leaf, "leaf");
  CASE_EXPECT_EQ(0, leaf.get_bus_node()->connect(middle.get_origin_configure().bus().listen(0)));
  auto connected = [&] {
    return middle.get_bus_node()->is_endpoint_available(4) && leaf.get_bus_node()->is_endpoint_available(5);
  };
  pump_apps_until(connected, std::chrono::seconds(8), middle, leaf);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) {
    return;
  }
  for (auto *node : {&middle, &leaf}) {
    put_topology_peer(*node, root.get_app_id(), 0);
    put_topology_peer(*node, 5, root.get_app_id());
    put_topology_peer(*node, 4, 5);
  }
  CASE_EXPECT_EQ(0, middle.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(3), root, middle,
                  leaf);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"first", "second"}));
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(root.get_atbus_connector(), 4));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(root.get_atbus_connector(), 5).attempts);
}

CASE_TEST(atapp_topology_change, discovery_watch_filters_unrelated_metadata) {
  struct observer : atapp::atapp_connector_impl {
    explicit observer(atapp::app &owner) : atapp_connector_impl(owner) {}
    uint32_t get_address_type(const atbus::channel::channel_address_t &) const noexcept override { return 0; }
    void on_discovery_event(atapp::etcd_discovery_action_t, const atapp::etcd_discovery_node::ptr_t &,
                            bool route_changed) override {
      changes.push_back(route_changed);
    }
    std::vector<bool> changes;
  };
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  const auto conf = get_topo_test_conf_path("atapp_test_isolation_1.yaml");
  const char *args[] = {"root", "-c", conf.c_str(), "start"};
  const auto result = root.init(nullptr, 4, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) {
    return;
  }
  access::set_allow_direct(root, true);
  auto connector = root.get_atbus_connector();
  auto listener = root.add_connector<observer>();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = root.get_service_discovery_module()->create_discovery_watcher_callback_list_wrapper(context);
  atapp::etcd_response_header header{};
  auto publish = [&](const std::string &metadata) {
    atapp::etcd_watcher::response_t batch{};
    batch.events.emplace_back();
    auto &event = batch.events.back();
    event.evt_type = atapp::etcd_watch_event::kPut;
    event.kv.key = "/by_id/peer-2";
    event.kv.value = R"({"id":2,"name":"peer","listen":["ipv4://127.0.0.1:22003"],"hostname":")" +
                     atbus::node::get_hostname() + R"(","metadata":)" + metadata + "}";
    event.kv.create_revision = 1;
    event.kv.mod_revision = ++header.revision;
    event.kv.version = header.revision;
    (*watch)(header, batch);
  };
  put_topology_peer(root, 2, 0);
  publish(R"({"name":"before","scope":"other"})");
  for (uint64_t id = 100; id < 164; ++id) {
    put_topology_peer(root, id, 2);
    register_route_address(root, id, "shm://0x4");
    CASE_EXPECT_EQ(0, send_test_message(root, id, "pending"));
  }
  advance_route(root);
  const auto visits = access::route_visits(connector);
  const auto users = access::proxy_visits(connector);
  const auto before = access::resolutions(connector);
  publish(R"({"name":"after","scope":"other"})");
  auto node = root.get_discovery_node_by_id(2);
  CASE_EXPECT_TRUE(node != nullptr && node->get_discovery_info().metadata().name() == "after");
  CASE_EXPECT_EQ(visits, access::route_visits(connector));
  CASE_EXPECT_EQ(users, access::proxy_visits(connector));
  advance_route(root);
  CASE_EXPECT_EQ(before, access::resolutions(connector));
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 2).attempts);

  // Changing scope makes this address eligible for all waiting children.
  publish(R"({"name":"after"})");
  CASE_EXPECT_TRUE(access::handle_info(connector, 100).dirty);
  access::set_sys_now(atapp::app::get_sys_now() + std::chrono::milliseconds(200));
  root.tick();
  const auto first = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(1u, first.attempts);
  CASE_EXPECT_EQ(64u, first.proxy_for_count);

  // Of these two labels only zone is inherited. Rechecking it must preserve the cooldown.
  const auto bound_visits = access::proxy_visits(connector);
  publish(R"({"name":"after","labels":{"other":"v1"}})");
  CASE_EXPECT_EQ(bound_visits, access::proxy_visits(connector));
  CASE_EXPECT_FALSE(access::handle_info(connector, 100).dirty);
  publish(R"({"name":"after","labels":{"other":"v1","zone":"east"}})");
  CASE_EXPECT_TRUE(listener->changes == std::vector<bool>({true, false, true, false, true}));
  CASE_EXPECT_TRUE(access::handle_info(connector, 100).dirty);
  CASE_EXPECT_EQ(0, send_test_message(root, 100, "append"));
  const auto after = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(first.attempts, after.attempts);
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, after.reconnect_next_timepoint);
}

CASE_TEST(atapp_topology_change, stagger_unbound_discovery_batch) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  CASE_EXPECT_TRUE(init_passive_root(root, true));
  auto co = root.get_atbus_connector();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = root.get_service_discovery_module()->create_discovery_watcher_callback_list_wrapper(context);
  atapp::etcd_response_header header{};
  auto publish = [&](bool with_address) {
    ++header.revision;
    atapp::etcd_watcher::response_t batch{};
    for (uint64_t i = 100; i < 164; ++i) {
      const auto name = "node-" + std::to_string(i);
      batch.events.emplace_back();
      auto &event = batch.events.back();
      event.evt_type = atapp::etcd_watch_event::kPut;
      event.kv.key = "/by_id/" + name + "-" + std::to_string(i);
      event.kv.value = R"({"id":)" + std::to_string(i) + R"(,"name":")" + name +
                       (with_address ? R"(","listen":["ipv4://127.0.0.1:21801"]})" : R"("})");
      event.kv.create_revision = 1;
      event.kv.mod_revision = header.revision;
      event.kv.version = header.revision;
    }
    (*watch)(header, batch);
  };
  put_topology_peer(root, 5, root.get_app_id());
  for (uint64_t i = 100; i < 164; ++i) {
    put_topology_peer(root, i, 5);
  }
  publish(false);
  for (uint64_t i = 100; i < 164; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, i, "pending"));
  }
  advance_route(root);
  const auto before = access::resolutions(co);
  publish(true);
  CASE_EXPECT_EQ(before, access::resolutions(co));
  advance_route(root);
  CASE_EXPECT_LT(access::resolutions(co) - before, 64u);
  finish_staggered_routes(root);
  CASE_EXPECT_EQ(64u, access::handle_info(co, 5).proxy_for_count);
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
}

CASE_TEST(atapp_topology_change, stagger_unbound_queues_after_ancestor_put) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  const bool ready = init_passive_root(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  put_topology_peer(root, 5, 0);
  auto connector = root.get_atbus_connector();
  constexpr size_t kChildren = 64;
  // IDs can share the same low bits across different service groups.
  for (size_t i = 0; i < kChildren; ++i) {
    const auto id = (256 * (i + 1)) + 8;
    put_topology_peer(root, id, 5);
    register_route_address(root, id, "ipv4://127.0.0.1:21801");
    CASE_EXPECT_EQ(0, send_test_message(root, id, "queued"));
  }
  advance_route(root);
  const auto before = access::resolutions(connector);
  put_topology_peer(root, 5, root.get_app_id());
  put_topology_peer(root, 5, root.get_app_id());
  CASE_EXPECT_EQ(before, access::resolutions(connector));
  advance_route(root);
  CASE_EXPECT_LT(access::resolutions(connector) - before, kChildren);
  finish_staggered_routes(root);
  const auto proxy = access::handle_info(connector, 5);
  CASE_EXPECT_EQ(kChildren, proxy.proxy_for_count);
  CASE_EXPECT_EQ(0u, proxy.attempts);
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
}

CASE_TEST(atapp_topology_change, reuse_direct_connection_after_topology_change) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "direct");
  setup_forward_response_callback(root, "sender");
  auto bus = root.get_bus_node();
  auto connector = root.get_atbus_connector();
  access::set_allow_direct(root, false);
  put_topology_peer(root, 2, root.get_app_id());
  register_route_address(root, 2, peer.get_origin_configure().bus().listen(0).c_str());
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "pending"));
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect(root.get_origin_configure().bus().listen(0)));
  pump_apps_until([] { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"pending"});
  auto *ep = root.get_endpoint(2);
  CASE_EXPECT_TRUE(ep != nullptr && bus->is_endpoint_available(2));
  if (ep == nullptr) {
    return;
  }

  // A topology change does not tear down the data channel. The bus still sends directly to 2.
  put_topology_peer(root, 7, root.get_app_id());
  put_topology_peer(root, 2, 7);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "downstream"));
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(0u, access::proxy_bus_id(connector, 2));
  put_topology_peer(root, 2, 0);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "neighbor"));
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  // Recreating only the business endpoint must also reuse the passive connection.
  root.remove_endpoint(2);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "rebound"));
  ep = root.get_endpoint(2);
  CASE_EXPECT_TRUE(ep != nullptr && ep->has_connection_handle());
  if (ep == nullptr) {
    return;
  }
  put_topology_peer(root, 7, 2);
  put_topology_peer(root, root.get_app_id(), 7);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "upstream"));
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 5; }, std::chrono::seconds(3), root, peer);
  const std::vector<std::string> expected{"pending", "downstream", "neighbor", "rebound", "upstream"};
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == expected);
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 2).attempts);
  CASE_EXPECT_FALSE(access::has_handle(connector, 7));

  // Once the original connection is gone, the current policy still forbids a new dial.
  CASE_EXPECT_EQ(0, bus->remove_endpoint(2));
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "wait"));
  advance_route(root);
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 2).attempts);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == expected);
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 7).attempts);
  root.remove_endpoint(2);
  CASE_EXPECT_EQ(1, g_topo_test_ctx.forward_response_count);
  CASE_EXPECT_EQ(EN_ATBUS_ERR_CLOSING, g_topo_test_ctx.last_forward_response_error);
}

CASE_TEST(atapp_topology_change, registered_proxy_waits_for_data_channel) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  const bool ready = init_passive_root(root, true);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto bus = root.get_bus_node();
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 2, 0);
  put_topology_peer(root, 7, 2);
  put_topology_peer(root, 4, 7);
  register_route_address(root, 2, "ipv4://127.0.0.1:22003");
  register_route_address(root, 7, "shm://0x7");
  register_route_address(root, 4, "shm://0x4");
  auto unready = atbus::endpoint::create(bus.get(), 2, atbus::node::get_pid(), atbus::node::get_hostname());
  CASE_EXPECT_EQ(0, bus->add_endpoint(unready));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  advance_route(root);
  CASE_EXPECT_EQ(2u, access::proxy_bus_id(connector, 4));
  const auto before = access::resolutions(connector);
  for (int i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "append"));
  }
  CASE_EXPECT_EQ(before, access::resolutions(connector));
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 2).attempts);
  CASE_EXPECT_EQ(0, bus->remove_endpoint(2));
  advance_route(root);
  const auto first = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(1u, first.attempts);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "during cooldown"));
  const auto waiting = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(first.attempts, waiting.attempts);
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, waiting.reconnect_next_timepoint);
}

CASE_TEST(atapp_topology_change, interrupted_registration_does_not_scan_shared_proxy) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  if (!init_passive_root(root, true)) {
    CASE_EXPECT_TRUE(false);
    return;
  }
  auto bus = root.get_bus_node();
  auto connector = root.get_atbus_connector();
  root.tick();
  put_topology_peer(root, 2, 0);
  register_route_address(root, 2, "ipv4://:22002");
  auto register_peer = [&] {
    auto peer = atbus::endpoint::create(bus.get(), 2, atbus::node::get_pid(), atbus::node::get_hostname());
    CASE_EXPECT_EQ(0, bus->add_endpoint(peer));
    CASE_EXPECT_FALSE(peer->is_available());
  };
  register_peer();
  for (uint64_t id = 100; id < 164; ++id) {
    put_topology_peer(root, id, 2);
    CASE_EXPECT_TRUE(root.mutable_endpoint(register_route_address(root, id, "shm://0x4")) != nullptr);
  }
  // Initial endpoint wakes can span several tick budgets. Finish them before starting the retry clocks.
  for (size_t i = 0; i < 64 && atapp::endpoint_check_test::wakes_next_tick(root); ++i) {
    advance_route(root);
  }
  CASE_EXPECT_FALSE(atapp::endpoint_check_test::wakes_next_tick(root));
  for (uint64_t id = 100; id < 116; ++id) {
    CASE_EXPECT_EQ(0, send_test_message(root, id, "queued"));
  }
  CASE_EXPECT_FALSE(atapp::endpoint_check_test::wakes_next_tick(root));
  CASE_EXPECT_EQ(64u, access::handle_info(connector, 2).proxy_for_count);
  const auto visits = access::proxy_visits(connector);
  const auto before = access::resolutions(connector);
  for (int i = 0; i < 3; ++i) {
    if (i != 0) {
      register_peer();
    }
    CASE_EXPECT_EQ(0, bus->remove_endpoint(2));
    advance_route(root);
    CASE_EXPECT_EQ(visits, access::proxy_visits(connector));
    CASE_EXPECT_EQ(before, access::resolutions(connector));
  }
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 2).attempts);
  CASE_EXPECT_FALSE(access::handle_info(connector, 163).dirty);

  // Pending queues retry independently. Only the first one can reserve the shared dial.
  access::set_sys_now(atapp::app::get_sys_now() + std::chrono::seconds(2));
  root.tick();
  const auto first = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(1u, first.attempts);
  CASE_EXPECT_EQ(before + 1, access::resolutions(connector));
  register_peer();
  CASE_EXPECT_EQ(0, bus->remove_endpoint(2));
  advance_route(root);
  const auto waiting = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(first.attempts, waiting.attempts);
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, waiting.reconnect_next_timepoint);
  CASE_EXPECT_EQ(visits, access::proxy_visits(connector));
}

CASE_TEST(atapp_topology_change, removal_before_ready_resumes_pending_route) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_forward_response_callback(root, "interrupted");
  setup_receive_callback(peer, "interrupted");
  auto bus = root.get_bus_node();
  auto connector = root.get_atbus_connector();
  // Registration exposes the endpoint before the data channel is available.
  auto unready = atbus::endpoint::create(bus.get(), 2, atbus::node::get_pid(), atbus::node::get_hostname());
  CASE_EXPECT_EQ(0, bus->add_endpoint(unready));
  CASE_EXPECT_FALSE(unready->is_available());
  register_route_address(root, 2, "ipv4://127.0.0.1:22003");
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "pending"));
  advance_route(root);
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 2).attempts);
  CASE_EXPECT_EQ(0, bus->remove_endpoint(2));
  advance_route(root);
  CASE_EXPECT_EQ(1u, access::handle_info(connector, 2).attempts);
  pump_apps_until([] { return g_topo_test_ctx.received_message_count > 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"pending"});
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
}

CASE_TEST(atapp_topology_change, in_flight_proxy_reuses_route_until_dirty) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  auto connector = root.get_atbus_connector();
  register_route_address(root, 2, "ipv4://127.0.0.1:22003");
  put_topology_peer(root, 4, 2);
  register_route_address(root, 4, "shm://0x4");
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  const auto first = access::handle_info(connector, 2);
  CASE_EXPECT_TRUE(first.dialing);
  const auto before = access::resolutions(connector);
  const auto visits = access::proxy_visits(connector);
  // Keep the peer's handshake pending past the shared deadline.
  access::set_sys_now(first.reconnect_next_timepoint);
  root.tick();
  for (int i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, 4, "append"));
  }
  CASE_EXPECT_EQ(before, access::resolutions(connector));
  CASE_EXPECT_EQ(visits, access::proxy_visits(connector));
  put_topology_peer(root, 7, 2);
  put_topology_peer(root, 4, 7);
  CASE_EXPECT_TRUE(access::handle_info(connector, 4).dirty);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "changed"));
  CASE_EXPECT_EQ(before + 1, access::resolutions(connector));
  CASE_EXPECT_EQ(7u, access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 7).attempts);
  const auto waiting = access::handle_info(connector, 2);
  CASE_EXPECT_TRUE(waiting.dialing);
  CASE_EXPECT_EQ(first.attempts, waiting.attempts);
  CASE_EXPECT_EQ(first.reconnect_next_timepoint, waiting.reconnect_next_timepoint);
  CASE_EXPECT_EQ(first.reconnect_retry_times, waiting.reconnect_retry_times);
}

CASE_TEST(atapp_topology_change, unbound_queue_recovers_on_passive_connection) {
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_passive_root(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_forward_response_callback(root, "passive");
  put_topology_peer(root, 0x404, 0);
  register_route_address(root, 0x404, "ipv4://127.0.0.1:21904");
  CASE_EXPECT_EQ(0, send_test_message(root, 0x404, "unbound"));
  auto *ep = root.get_endpoint(0x404);
  CASE_EXPECT_TRUE(ep != nullptr && !ep->has_connection_handle() && ep->get_pending_message_count() == 1);
  put_topology_peer(root, 0x404, root.get_app_id());
  const auto conf = get_topo_test_conf_path("atapp_test_topo_4.yaml");
  const char *args[] = {"peer", "-c", conf.c_str(), "start"};
  const auto result = peer.init(nullptr, 4, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) {
    return;
  }
  setup_receive_callback(peer, "passive");
  pump_apps_until([] { return g_topo_test_ctx.received_message_count != 0; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>{"unbound"});
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(root.get_atbus_connector(), 0x404).attempts);
}

CASE_TEST(atapp_topology_change, expired_watch_send_does_not_dial_on_idle_timeout) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root;
  const bool initialized = init_passive_root(root, true);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  CASE_EXPECT_TRUE(atapp::endpoint_check_test::interval(root) == std::chrono::hours(2));
  setup_forward_response_callback(root, "expired");
  put_topology_peer(root, 2, 0);
  auto module = root.get_service_discovery_module();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = module->create_discovery_watcher_callback_list_wrapper(context);
  auto callback = module->add_on_node_discovery_event(
      [&](atapp::etcd_discovery_action_t action, const atapp::etcd_discovery_node::ptr_t &) {
        if (action == atapp::etcd_discovery_action_t::kPut) {
          CASE_EXPECT_EQ(0, send_test_message(root, 2, "expires before first retry"));
        }
      });
  auto cleanup = gsl::finally([&] { module->remove_on_node_event(callback); });
  atapp::etcd_response_header header{};
  header.revision = 1;
  atapp::etcd_watcher::response_t batch{};
  batch.events.emplace_back();
  auto &event = batch.events.back();
  event.evt_type = atapp::etcd_watch_event::kPut;
  event.kv.key = "/by_id/worker-2";
  event.kv.value = R"({"id":2,"name":"worker","listen":["ipv4://:22002"]})";
  event.kv.create_revision = 1;
  event.kv.mod_revision = 1;
  event.kv.version = 1;
  (*watch)(header, batch);
  auto *ep = root.get_endpoint(2);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 1);
  if (ep == nullptr) {
    return;
  }
  const auto gc = ep->get_gc_timepoint();
  access::set_sys_now(ep->get_next_pending_message_timeout());
  root.tick();
  CASE_EXPECT_EQ(1, g_topo_test_ctx.forward_response_count);
  CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_topo_test_ctx.last_forward_response_error);
  CASE_EXPECT_EQ(0u, access::handle_info(root.get_atbus_connector(), 2).attempts);
  access::set_sys_now(gc + std::chrono::milliseconds(1));
  root.tick();
  CASE_EXPECT_EQ(0u, root.get_bus_node()->get_connection_timer_size());
  CASE_EXPECT_FALSE(access::has_handle(root.get_atbus_connector(), 2));
  CASE_EXPECT_TRUE(root.get_endpoint(2) == nullptr);
  CASE_EXPECT_EQ(1, g_topo_test_ctx.forward_response_count);
}

CASE_TEST(atapp_topology_change, discovery_watch_preserves_explicit_start_and_unrelated_send) {
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_receive_callback(peer, "watch");
  setup_forward_response_callback(root, "watch");
  auto connector = root.get_atbus_connector();
  auto module = root.get_service_discovery_module();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = module->create_discovery_watcher_callback_list_wrapper(context);
  auto callback = module->add_on_node_discovery_event(
      [&](atapp::etcd_discovery_action_t action, const atapp::etcd_discovery_node::ptr_t &discovery) {
        if (action != atapp::etcd_discovery_action_t::kPut) {
          return;
        }
        if (discovery->get_discovery_info().id() == 2) {
          CASE_EXPECT_TRUE(root.mutable_endpoint(discovery) != nullptr);
          CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 2).attempts);
        } else {
          CASE_EXPECT_EQ(0, send_test_message(root, 2, "during watch"));
        }
      });
  auto cleanup = gsl::finally([&] { module->remove_on_node_event(callback); });
  atapp::etcd_response_header header{};
  auto put = [&](const std::string &key, const std::string &value) {
    atapp::etcd_watcher::response_t batch{};
    batch.events.emplace_back();
    auto &event = batch.events.back();
    event.evt_type = atapp::etcd_watch_event::kPut;
    event.kv.key = key;
    event.kv.value = value;
    event.kv.create_revision = ++header.revision;
    event.kv.mod_revision = header.revision;
    event.kv.version = 1;
    (*watch)(header, batch);
  };
  put("/by_id/peer-2", R"({"id":2,"name":"peer","listen":["ipv4://127.0.0.1:22003"],"hostname":")" +
                           atbus::node::get_hostname() + R"("})");
  advance_route(root);
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 2).attempts);
  pump_apps_until([&] { return root.get_bus_node()->is_endpoint_available(2); }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "before"));
  pump_apps_until([] { return g_topo_test_ctx.received_message_count == 1; }, std::chrono::seconds(3), root, peer);
  const auto before = atapp::test_access::resolutions(connector);
  put("/by_id/other-8", R"({"id":8,"name":"other","listen":["ipv4://127.0.0.1:22008"]})");
  auto *ep = root.get_endpoint(2);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 1);
  advance_route(root);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_pending_message_count() == 0);
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "after"));
  pump_apps_until([] { return g_topo_test_ctx.received_message_count >= 3; }, std::chrono::seconds(3), root, peer);
  CASE_EXPECT_TRUE(g_topo_test_ctx.received_messages == std::vector<std::string>({"before", "during watch", "after"}));
  CASE_EXPECT_EQ(0, g_topo_test_ctx.forward_response_count);
  CASE_EXPECT_EQ(before, atapp::test_access::resolutions(connector));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 2).attempts);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 8));
}

CASE_TEST(atapp_topology_change, disconnect_before_pending_expiry_keeps_idle_cleanup) {
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  setup_forward_response_callback(root, "disconnect");
  auto ep = root.mutable_endpoint(make_downstream_discovery(2));
  CASE_EXPECT_TRUE(ep != nullptr);
  if (!ep) {
    return;
  }
  CASE_EXPECT_EQ(0, send_test_message(root, 2, "expire"));
  auto bus = root.get_bus_node();
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect("ipv4://127.0.0.1:21703"));
  // Poll only the transport on root. The queue must remain untouched until the expiry tick.
  pump_apps_until(
      [&] {
        bus->poll();
        return bus->is_endpoint_available(2) && peer.get_bus_node()->is_endpoint_available(root.get_app_id()) &&
               bus->get_connection_timer_size() == 0;
      },
      std::chrono::seconds(3), peer);
  CASE_EXPECT_TRUE(ep->get_ready_connection_handle() != nullptr);
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(0, peer.get_bus_node()->disconnect(root.get_app_id()));
  CASE_EXPECT_EQ(0, bus->disconnect(2));
  atapp::test_access::set_sys_now(ep->get_next_pending_message_timeout());
  root.tick();
  CASE_EXPECT_EQ(1, g_topo_test_ctx.forward_response_count);
  CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_topo_test_ctx.last_forward_response_error);
  atapp::test_access::set_sys_now(ep->get_gc_timepoint() + std::chrono::seconds(1));
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(2) == nullptr);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(root.get_atbus_connector(), 2));
  CASE_EXPECT_EQ(0u, atapp::endpoint_check_test::wakers(root));
  CASE_EXPECT_EQ(1, g_topo_test_ctx.forward_response_count);
}

CASE_TEST(atapp_topology_change, physical_ready_visits_bound_targets_once) {
  using access = atapp::test_access;
  auto restore = reset_route_case();
  atapp::app root, peer;
  const bool ready = init_route_peers(root, peer);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  constexpr size_t kChildren = 64;
  for (size_t i = 0; i < kChildren; ++i) {
    const auto id = i + 100;
    put_topology_peer(root, id, 2);
    auto discovery = register_route_address(root, id, "shm://0x4");
    CASE_EXPECT_TRUE(root.mutable_endpoint(discovery) != nullptr);
  }
  advance_route(root);
  auto connector = root.get_atbus_connector();
  const auto visits = access::proxy_visits(connector);
  const auto resolutions = access::resolutions(connector);
  CASE_EXPECT_EQ(kChildren, access::handle_info(connector, 2).proxy_for_count);
  CASE_EXPECT_EQ(0, peer.get_bus_node()->connect("ipv4://127.0.0.1:21703"));
  auto bus = root.get_bus_node();
  pump_apps_until(
      [&] {
        bus->poll();
        return bus->is_endpoint_available(2);
      },
      std::chrono::seconds(3), peer);
  CASE_EXPECT_FALSE(atapp::endpoint_check_test::wakes_next_tick(root));
  CASE_EXPECT_EQ(kChildren, access::proxy_visits(connector) - visits);
  CASE_EXPECT_EQ(resolutions, access::resolutions(connector));
  CASE_EXPECT_EQ(0u, access::handle_info(connector, 2).attempts);
  CASE_EXPECT_TRUE(access::is_ready(connector, 100));
  CASE_EXPECT_FALSE(access::handle_info(connector, 100).dirty);
  CASE_EXPECT_EQ(0, send_test_message(root, 100, "reuse"));
  CASE_EXPECT_EQ(resolutions, access::resolutions(connector));
}

// Hold 2's first TCP handshake open across a deadline. Its consumers must share one dial and one cooldown.
static void check_shared_physical_retry(size_t idle_count, size_t activate = 0) {
  using access = atapp::test_access;
  atapp::app root, peer;
  auto restore = gsl::finally([] { access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool ready = init_passive_root(root, true);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  const auto conf = get_topo_test_conf_path("atapp_test_discovery_3.yaml");
  const char *args[] = {"peer", "-c", conf.c_str(), "-id", "2", "start"};
  const auto result = peer.init(nullptr, 6, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) {
    return;
  }
  auto connector = root.get_atbus_connector();
  auto bus = root.get_bus_node();
  auto remote = peer.get_bus_node();
  size_t accepts = 0;
  auto original = remote->get_on_new_connection_handle();
  auto restore_accept = gsl::finally([&] { remote->set_on_new_connection_handle(original); });
  remote->set_on_new_connection_handle([&](const atbus::node &owner, const atbus::connection *conn) {
    if (conn && conn->check_flag(atbus::connection::flag_t::kServerMode) &&
        conn->get_status() == atbus::connection::state_t::kHandshaking) {
      ++accepts;
      auto incoming = conn->watch();
      incoming->reset();
      return 0;
    }
    return original ? original(owner, conn) : 0;
  });
  auto &registry = root.get_service_discovery_module()->get_global_discovery();
  put_topology_peer(root, 2, 0);
  atapp::protocol::atapp_discovery info;
  peer.pack(info);
  auto parent = make_downstream_discovery(2);
  parent->copy_from(info, atapp::etcd_data_version(), 0);
  registry.add_node(parent);
  auto bind_child = [&](atapp::app_id_t id) {
    put_topology_peer(root, id, 2);
    auto child = make_downstream_discovery(id);
    auto record = child->get_discovery_info();
    record.set_listen(0, "shm://0x" + std::to_string(id));
    child->copy_from(record, atapp::etcd_data_version(), 0);
    registry.add_node(child);
    CASE_EXPECT_TRUE(root.mutable_endpoint(child) != nullptr);
    CASE_EXPECT_EQ(2u, access::proxy_bus_id(connector, id));
  };
  bind_child(4);
  bind_child(6);
  for (size_t i = 0; i < idle_count; ++i) {
    bind_child(i + 100);
  }
  auto first = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(idle_count + 2, first.proxy_for_count);
  CASE_EXPECT_TRUE(first.dialing);
  CASE_EXPECT_EQ(1u, first.attempts);
  CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
  const auto routes = access::resolutions(connector);
  const auto visited = access::route_visits(connector);
  const auto users = access::proxy_visits(connector);
  auto watch = access::topology_watch(root);
  atapp::etcd_response_header header{};
  header.revision = 1;
  atapp::etcd_watcher::response_t batch{};
  for (auto id : {4u, 2u, 2u, 6u, 4u}) {
    batch.events.emplace_back();
    auto &event = batch.events.back();
    event.evt_type = atapp::etcd_watch_event::kPut;
    event.kv.key = "/topology/peer-" + std::to_string(id);
    event.kv.value =
        R"({"name":"peer","id":)" + std::to_string(id) + R"(,"upstream_id":)" + std::to_string(id == 2 ? 0 : 2) + "}";
    event.kv.create_revision = 1;
    event.kv.mod_revision = ++header.revision;
    event.kv.version = header.revision;
  }
  (*watch)(header, batch);
  CASE_EXPECT_EQ(idle_count + 3, access::route_visits(connector) - visited);
  CASE_EXPECT_EQ(idle_count + 2, access::proxy_visits(connector) - users);
  CASE_EXPECT_EQ(routes, access::resolutions(connector));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  CASE_EXPECT_EQ(0, send_test_message(root, 6, "second"));
  // The first requester is removed and recreated during the in-flight attempt.
  root.remove_endpoint(4);
  CASE_EXPECT_TRUE(root.mutable_endpoint(root.get_discovery_node_by_id(4)) != nullptr);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "replacement"));
  CASE_EXPECT_TRUE(first.reconnect_next_timepoint == access::handle_info(connector, 2).reconnect_next_timepoint);
  const auto topology_before = access::route_visits(connector);
  const auto downstream_before = access::proxy_visits(connector);
  access::set_sys_now(first.reconnect_next_timepoint);
  root.tick();
  CASE_EXPECT_EQ(1u, access::handle_info(connector, 2).attempts);
  CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
  auto finish = [&] {
    pump_apps_until([&] { return bus->get_connection_timer_size() == 0; }, std::chrono::seconds(8), root, peer);
    CASE_EXPECT_FALSE(access::handle_info(connector, 2).dialing);
  };
  finish();
  CASE_EXPECT_EQ(1u, accepts);
  const auto resolutions_before = access::resolutions(connector);
  access::set_sys_now(atapp::app::get_sys_now() + std::chrono::seconds(2));
  root.tick();
  auto second = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(2u, second.attempts);
  CASE_EXPECT_EQ(2u, second.reconnect_retry_times);
  CASE_EXPECT_EQ(1u, bus->get_connection_timer_size());
  CASE_EXPECT_EQ(1u, access::resolutions(connector) - resolutions_before);
  CASE_EXPECT_EQ(0, send_test_message(root, 6, "more"));
  CASE_EXPECT_TRUE(second.reconnect_next_timepoint == access::handle_info(connector, 2).reconnect_next_timepoint);
  finish();
  CASE_EXPECT_EQ(2u, accepts);
  CASE_EXPECT_EQ(topology_before, access::route_visits(connector));
  CASE_EXPECT_EQ(downstream_before, access::proxy_visits(connector));
  CASE_EXPECT_EQ(1u, root.get_endpoint(4)->get_pending_message_count());
  CASE_EXPECT_EQ(2u, root.get_endpoint(6)->get_pending_message_count());

  // A changed address fails synchronously on the next attempt. A hot reload only affects its new delay.
  info.clear_gateways();
  info.clear_listen();
  info.add_listen("ipv4://:22004");
  parent->copy_from(info, atapp::etcd_data_version(), 0);
  connector->on_discovery_event(atapp::etcd_discovery_action_t::kPut, parent);
  access::set_retry_intervals(root, 8, 60);
  access::set_sys_now(root.get_next_tick_time());
  root.tick();
  CASE_EXPECT_EQ(second.reconnect_next_timepoint, access::handle_info(connector, 2).reconnect_next_timepoint);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "renew"));
  CASE_EXPECT_EQ(0, send_test_message(root, 6, "renew"));
  for (size_t i = 0; i < activate; ++i) {
    CASE_EXPECT_EQ(0, send_test_message(root, i + 100, "active"));
  }
  // Recover lost wakes without having the physical peer inspect any of its users.
  atapp::endpoint_check_test::lose_wakers(root);
  atapp::endpoint_check_test::round(root);
  const auto topology = access::route_visits(connector);
  const auto proxies = access::proxy_visits(connector);
  const auto attempts = access::resolutions(connector);
  access::set_sys_now(second.reconnect_next_timepoint);
  const auto start = std::chrono::steady_clock::now();
  root.tick();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  const auto third = access::handle_info(connector, 2);
  CASE_EXPECT_EQ(3u, third.attempts);
  CASE_EXPECT_FALSE(third.dialing);
  // set_sys_now adjusts an offset. tick() samples the clock again before the physical dial.
  const auto dial_time = third.reconnect_next_timepoint - std::chrono::seconds(32);
  CASE_EXPECT_GE(dial_time, second.reconnect_next_timepoint);
  CASE_EXPECT_LE(dial_time, atapp::app::get_sys_now());
  CASE_EXPECT_EQ(1u, access::resolutions(connector) - attempts);
  CASE_EXPECT_EQ(topology, access::route_visits(connector));
  CASE_EXPECT_EQ(proxies, access::proxy_visits(connector));
  CASE_MSG_INFO() << "shared retry, idle=" << idle_count - activate << ", active=" << activate + 2
                  << ", tick_us=" << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count() << '\n';
}

CASE_TEST(atapp_topology_change, new_message_preserves_shared_backoff) { check_shared_physical_retry(0); }

CASE_TEST(atapp_topology_change, shared_retry_work_independent_of_idle_users) { check_shared_physical_retry(256); }

CASE_TEST(atapp_topology_change, shared_retry_coalesces_many_active_users) { check_shared_physical_retry(256, 30); }

CASE_TEST(atapp_topology_change, resume_only_branches_using_available_proxy) { check_suspended_proxy_route(true); }

CASE_TEST(atapp_topology_change, pending_child_waits_for_connected_parent_put) {
  check_suspended_proxy_route(false, true);
}

CASE_TEST(atapp_topology_change, connected_proxy_outside_send_route_does_not_wake_queue) {
  check_suspended_proxy_route(false);
}

CASE_TEST(atapp_topology_change, resume_via_new_proxy_before_topology_event) {
  check_new_proxy_route(route_update::registry_only);
}

CASE_TEST(atapp_topology_change, resume_via_new_proxy_with_cached_discovery) {
  check_new_proxy_route(route_update::topology_event);
}

CASE_TEST(atapp_topology_change, resume_via_new_proxy_with_global_discovery) {
  check_new_proxy_route(route_update::topology_with_discovery);
}

CASE_TEST(atapp_topology_change, suspended_queue_wakes_on_shared_proxy_rebind) {
  check_new_proxy_route(route_update::shared_suspended);
}

CASE_TEST(atapp_topology_change, active_queue_wakes_on_shared_proxy_rebind) {
  check_new_proxy_route(route_update::shared_active);
}

CASE_TEST(atapp_topology_change, return_to_original_proxy_before_intermediate_event) {
  check_new_proxy_route(route_update::revert_before_event);
}

CASE_TEST(atapp_topology_change, restore_pending_route_with_unchanged_parent) {
  check_new_proxy_route(route_update::restore_same_parent);
}

CASE_TEST(atapp_topology_change, rebind_sibling_keeps_missing_route_pending) {
  check_new_proxy_route(route_update::rebind_sibling);
}

CASE_TEST(atapp_topology_change, resume_after_ancestor_moves_and_returns) {
  check_new_proxy_route(route_update::move_ancestor);
}

CASE_TEST(atapp_topology_change, shared_ancestor_wakes_reachable_sibling) {
  check_new_proxy_route(route_update::move_shared_ancestor);
}

CASE_TEST(atapp_topology_change, shared_ancestor_skips_deleted_sibling) {
  check_new_proxy_route(route_update::sibling_deleted);
}

CASE_TEST(atapp_topology_change, shared_ancestor_skips_rerouted_sibling) {
  check_new_proxy_route(route_update::sibling_moved);
}

CASE_TEST(atapp_topology_change, ancestor_recovers_before_deleted_child) {
  check_new_proxy_route(route_update::restore_parent_first);
}

CASE_TEST(atapp_topology_change, compressed_proxy_disconnect_after_ancestor_only_put) {
  check_new_proxy_route(route_update::compressed_route);
}

CASE_TEST(atapp_topology_change, compressed_proxy_disconnect_preserves_deleted_topology) {
  check_new_proxy_route(route_update::compressed_route_deleted);
}

CASE_TEST(atapp_topology_change, compressed_proxy_move_with_old_hop_online) {
  check_new_proxy_route(route_update::compressed_route_pending);
}

CASE_TEST(atapp_topology_change, compressed_proxy_move_wakes_existing_queue) {
  check_new_proxy_route(route_update::compressed_route_queued);
}

CASE_TEST(atapp_topology_change, compressed_proxy_rebinds_children_when_parent_connects) {
  check_new_proxy_route(route_update::compressed_route_parent_created);
}

CASE_TEST(atapp_topology_change, compressed_proxy_grandparent_move_wakes_existing_queue) {
  check_new_proxy_route(route_update::compressed_route_grandparent_moved);
}

CASE_TEST(atapp_topology_change, compressed_proxy_move_wakes_leaf_below_idle_parent) {
  check_new_proxy_route(route_update::move_above_idle_parent);
}

CASE_TEST(atapp_topology_change, compressed_proxy_move_wakes_leaf_below_proxy_only_parent) {
  check_new_proxy_route(route_update::move_above_proxy_only_parent);
}

CASE_TEST(atapp_topology_change, enqueue_after_ancestor_move_resumes_suspended_parent) {
  check_queue_after_ancestor_move(ancestor_move::suspended, false);
}

CASE_TEST(atapp_topology_change, enqueue_after_ancestor_move_resumes_suspended_proxy_only_parent) {
  check_queue_after_ancestor_move(ancestor_move::suspended, true);
}

CASE_TEST(atapp_topology_change, enqueue_after_ancestor_move_replaces_ready_route) {
  check_queue_after_ancestor_move(ancestor_move::ready, false);
}

CASE_TEST(atapp_topology_change, enqueue_after_ancestor_move_replaces_ready_proxy_only_route) {
  check_queue_after_ancestor_move(ancestor_move::ready, true);
}

CASE_TEST(atapp_topology_change, consecutive_indirect_proxies_replace_ready_route_on_enqueue) {
  check_queue_after_ancestor_move(ancestor_move::ready, false, 8);
}

CASE_TEST(atapp_topology_change, consecutive_indirect_proxies_replace_ready_proxy_only_route_on_enqueue) {
  check_queue_after_ancestor_move(ancestor_move::ready, true, 8);
}

CASE_TEST(atapp_topology_change, consecutive_indirect_proxies_resume_suspended_route_on_enqueue) {
  check_queue_after_ancestor_move(ancestor_move::suspended, true, 8);
}

CASE_TEST(atapp_topology_change, consecutive_indirect_proxies_rebind_without_discovery) {
  check_queue_after_ancestor_move(ancestor_move::missing_discovery, true, 8);
}

CASE_TEST(atapp_topology_change, consecutive_indirect_proxies_rebind_after_failed_retry) {
  check_queue_after_ancestor_move(ancestor_move::retry, true, 8);
}

CASE_TEST(atapp_topology_change, late_hop_put_wakes_queue_through_proxy_only_parent) {
  check_queue_after_ancestor_move(ancestor_move::ready, true, 8, true);
}

CASE_TEST(atapp_topology_change, late_hop_put_wakes_queue_without_proxy_discovery) {
  check_queue_after_ancestor_move(ancestor_move::missing_discovery, true, 2, true);
}

CASE_TEST(atapp_topology_change, late_hop_put_wakes_remaining_queue_after_failed_retry) {
  check_queue_after_ancestor_move(ancestor_move::retry, true, 8, true);
}

CASE_TEST(atapp_topology_change, late_hop_put_wakes_queue_through_active_parent) {
  check_queue_after_ancestor_move(ancestor_move::ready, false, 8, true);
}

CASE_TEST(atapp_topology_change, late_hop_put_rebinds_previous_proxy_user_during_direct_backoff) {
  check_queue_after_ancestor_move(ancestor_move::allow_direct, false, 8, true);
}

CASE_TEST(atapp_topology_change, late_hop_put_wakes_queue_after_suspended_proxy_resumes) {
  check_queue_after_ancestor_move(ancestor_move::suspended, true, 8, true);
}

CASE_TEST(atapp_topology_change, restored_parent_rebinds_after_missed_hop_put) {
  check_queue_after_ancestor_move(ancestor_move::restored_parent, true, 2, true);
}

CASE_TEST(atapp_topology_change, late_hop_wakes_queue_below_connected_parent) {
  check_pending_after_parent_move(parent_state::connected, false);
}

CASE_TEST(atapp_topology_change, late_hop_wakes_queue_after_moved_parent_disconnects) {
  check_pending_after_parent_move(parent_state::disconnected, false);
}

CASE_TEST(atapp_topology_change, connected_parent_move_preserves_shared_hop_backoff) {
  check_pending_after_parent_move(parent_state::connected, true);
}

CASE_TEST(atapp_topology_change, suspended_queue_follows_late_hop_without_new_send) {
  check_pending_after_parent_move(parent_state::suspended, false);
}

CASE_TEST(atapp_topology_change, suspended_queue_follows_shared_hop_without_resetting_backoff) {
  check_pending_after_parent_move(parent_state::suspended, true);
}

CASE_TEST(atapp_topology_change, passive_proxy_preserves_rebound_sibling_backoff) {
  check_passive_proxy_reuse(proxy_reuse::rebind);
}

CASE_TEST(atapp_topology_change, passive_proxy_can_dial_for_another_child) {
  check_passive_proxy_reuse(proxy_reuse::dial_for_child);
}

CASE_TEST(atapp_topology_change, queued_sibling_selects_passive_peer_on_rebind) {
  check_passive_proxy_reuse(proxy_reuse::dial_for_rebound_child);
}

CASE_TEST(atapp_topology_change, passive_proxy_can_be_promoted_and_dial) {
  check_passive_proxy_reuse(proxy_reuse::dial_self);
}

CASE_TEST(atapp_topology_change, resuming_child_does_not_dial_indirect_proxy) {
  check_passive_proxy_reuse(proxy_reuse::resume_chain);
}

CASE_TEST(atapp_topology_change, resumed_proxy_timer_does_not_dial_after_topology_change) {
  check_passive_proxy_reuse(proxy_reuse::move_resumed_chain);
}

CASE_TEST(atapp_topology_change, suspended_peer_move_waits_for_passive_connection) {
  check_peer_recovery(peer_recovery::passive);
}

CASE_TEST(atapp_topology_change, suspended_peer_move_dials_on_new_message) {
  check_peer_recovery(peer_recovery::resume);
}

CASE_TEST(atapp_topology_change, new_message_dials_previously_passive_peer) {
  check_peer_recovery(peer_recovery::disconnect);
}

CASE_TEST(atapp_topology_change, new_message_prefers_direct_address_after_passive_disconnect) {
  check_peer_recovery(peer_recovery::direct);
}

CASE_TEST(atapp_topology_change, resume_cannot_skip_missing_peer_discovery) {
  check_peer_recovery(peer_recovery::missing_discovery);
}

CASE_TEST(atapp_topology_change, simplex_parent_put_selects_next_peer) {
  check_peer_recovery(peer_recovery::parent_put);
}

CASE_TEST(atapp_topology_change, simplex_parent_put_reuses_connected_peer) {
  check_peer_recovery(peer_recovery::parent_put_connected);
}

CASE_TEST(atapp_topology_change, simplex_parent_put_stops_at_next_missing_discovery) {
  check_peer_recovery(peer_recovery::parent_put_missing_next);
}

CASE_TEST(atapp_topology_change, simplex_parent_put_preserves_suspension_and_passive_recovery) {
  check_peer_recovery(peer_recovery::parent_put_suspended);
}

CASE_TEST(atapp_topology_change, repeated_topology_put_cannot_skip_missing_proxy_discovery) {
  check_peer_recovery(peer_recovery::chain_repeat_topology);
}

CASE_TEST(atapp_topology_change, resume_cannot_skip_missing_proxy_discovery_in_chain) {
  check_peer_recovery(peer_recovery::chain_resume);
}

CASE_TEST(atapp_topology_change, discovery_put_wakes_pending_leaf_below_idle_parent) {
  check_peer_recovery(peer_recovery::chain_put);
}

CASE_TEST(atapp_topology_change, discovery_put_after_parent_promotion_preserves_leaf_backoff) {
  check_peer_recovery(peer_recovery::chain_promote_pending);
}

CASE_TEST(atapp_topology_change, first_send_after_simplex_put_selects_peer) {
  check_peer_recovery(peer_recovery::first_send_after_put);
}

CASE_TEST(atapp_topology_change, first_send_after_simplex_put_reuses_siblings_connection) {
  check_peer_recovery(peer_recovery::sibling_send_after_put);
}

CASE_TEST(atapp_topology_change, suspended_consecutive_discovery_puts_recover_passively) {
  check_peer_recovery(peer_recovery::suspended_missing_next);
}

CASE_TEST(atapp_topology_change, new_send_after_passive_disconnect_with_pending_queue) {
  check_peer_recovery(peer_recovery::disconnect_pending);
}

CASE_TEST(atapp_topology_change, new_send_after_passive_peer_move_with_pending_queue) {
  check_peer_recovery(peer_recovery::move_pending);
}

CASE_TEST(atapp_topology_change, suspended_peer_move_waits_through_discovery_put) {
  check_peer_recovery(peer_recovery::delayed_discovery);
}

CASE_TEST(atapp_topology_change, compressed_proxy_move_wakes_leaf_skipping_connected_grandparent) {
  check_new_proxy_route(route_update::move_connected_grandparent);
}

CASE_TEST(atapp_topology_change, compressed_proxy_move_reaches_leaf_beyond_connected_grandparent) {
  check_new_proxy_route(route_update::move_above_connected_grandparent);
}

CASE_TEST(atapp_topology_change, compressed_proxy_move_follows_restored_child_with_descendants) {
  check_new_proxy_route(route_update::restore_child_with_descendants);
}

CASE_TEST(atapp_topology_change, compressed_proxy_move_rebinds_unready_idle_leaf) {
  atapp::app root;
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 2, root.get_app_id());
  put_topology_peer(root, 5, root.get_app_id());
  put_topology_peer(root, 3, 2);
  put_topology_peer(root, 4, 3);
  auto leaf = root.mutable_endpoint(make_downstream_discovery(4));
  CASE_EXPECT_TRUE(leaf != nullptr && leaf->has_connection_handle());
  if (leaf == nullptr) return;
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 4));
  CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));

  // A move only invalidates an idle leaf. Its first send must follow 5.
  put_topology_peer(root, 3, 5);
  CASE_EXPECT_EQ(0u, leaf->get_pending_message_count());
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
  CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "first"));
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, 4));
  const auto proxy = atapp::test_access::handle_info(connector, 5);
  CASE_EXPECT_TRUE(proxy.timer_handle.expired());
  CASE_EXPECT_EQ(0u, proxy.attempts);

  // Repeated notifications for the skipped peer and the actual proxy must preserve the current retry.
  put_topology_peer(root, 3, 5);
  put_topology_peer(root, 5, root.get_app_id());
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_TRUE(proxy.timer_handle.expired());
  CASE_EXPECT_EQ(proxy.reconnect_retry_times, atapp::test_access::handle_info(connector, 5).reconnect_retry_times);
  root.remove_endpoint(4);
  CASE_EXPECT_TRUE(proxy.timer_handle.expired());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
}

CASE_TEST(atapp_topology_change, compressed_proxy_move_restarts_on_new_path) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool initialized = init_passive_root(root);
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = root.get_atbus_connector();
  put_topology_peer(root, 2, root.get_app_id());
  put_topology_peer(root, 5, root.get_app_id());
  put_topology_peer(root, 3, 2);
  put_topology_peer(root, 4, 3);
  auto target = root.mutable_endpoint(make_downstream_discovery(4));
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) return;
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "old"));
  if (!wait_for_passive_proxy(root, 2)) {
    return;
  }

  // Neither proxy is connected. A new enqueue must restart on 5 even without a PUT for 4.
  put_topology_peer(root, 3, 5);
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).timer_handle.expired());
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 5).timer_handle.expired());
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "new"));
  CASE_EXPECT_EQ(5u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  const auto proxy = atapp::test_access::handle_info(connector, 5);
  CASE_EXPECT_TRUE(proxy.exists && proxy.timer_handle.expired());
  CASE_EXPECT_EQ(0u, proxy.attempts);
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).timer_handle.expired());
  CASE_EXPECT_EQ(2u, target->get_pending_message_count());
  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 5));
}

CASE_TEST(atapp_topology_change, proxy_recovery_wakes_leaf_through_ready_intermediate) {
  check_new_proxy_route(route_update::ready_intermediate);
}

CASE_TEST(atapp_topology_change, promotion_after_reparent_has_no_business_cycle) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  auto connector = root.get_atbus_connector();
  auto restore_time =
      gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  root.tick();

  // Move 3 under 4 while the idle leaf still holds the old physical binding.
  put_topology_peer(root, 4, root.get_app_id());
  put_topology_peer(root, 3, 4);
  auto promoted = root.mutable_endpoint(make_downstream_discovery(3));
  CASE_EXPECT_TRUE(promoted != nullptr && promoted->has_connection_handle());
  if (!promoted) return;

  auto state = atapp::test_access::handle_info(connector, 3);
  CASE_EXPECT_TRUE(state.exists);
  // Only the new target is resolved. The stale binding of idle 4 cannot form a forwarding cycle.
  CASE_EXPECT_EQ(4u, state.proxy_bus_id);
  CASE_EXPECT_TRUE(state.timer_handle.expired());
  CASE_EXPECT_EQ(0u, state.attempts);
  atapp::test_access::set_sys_now(promoted->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_FALSE(promoted->has_connection_handle());
}

CASE_TEST(atapp_topology_change, release_until_active_proxy) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  auto connector = root.get_atbus_connector();
  auto active = root.mutable_endpoint(make_downstream_discovery(3));
  CASE_EXPECT_TRUE(active != nullptr);
  if (active == nullptr) return;
  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  CASE_EXPECT_EQ(0u, active->get_pending_message_count());
  CASE_EXPECT_TRUE(active->has_connection_handle());
  root.remove_endpoint(3);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, rebind_to_existing_ancestor) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  // Only the caller has a snapshot of 4. Losing 3 while detaching 2 would leave 4 waiting for discovery.
  auto connector = root.get_atbus_connector();
  CASE_EXPECT_TRUE(root.get_discovery_node_by_id(4) == nullptr);
  put_topology_peer(root, 4, 3);
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 4).dirty);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "route"));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, out_of_order_proxy_reparent) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  auto connector = root.get_atbus_connector();
  root.get_service_discovery_module()->get_global_discovery().add_node(make_downstream_discovery(4));
  auto active = root.mutable_endpoint(make_downstream_discovery(3));
  CASE_EXPECT_TRUE(active != nullptr && active->has_connection_handle());
  if (active == nullptr || !active->has_connection_handle()) return;

  // The event for 3 arrives first. Linking it to 4 now would close a cycle through 2.
  put_topology_peer(root, 3, 4);
  CASE_EXPECT_EQ(0u, atapp::test_access::proxy_bus_id(connector, 3));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 4).proxy_for_count);

  // The rejected edge must be applied when the cycle is broken, even without a second PUT for 3.
  put_topology_peer(root, 4, root.get_app_id());
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, 3).dirty);
  CASE_EXPECT_EQ(0, send_test_message(root, 4, "new parent"));
  CASE_EXPECT_EQ(0, send_test_message(root, 3, "new child"));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_EQ(0u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(4u, atapp::test_access::proxy_bus_id(connector, 3));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 4).proxy_for_count);
  root.remove_endpoint(3);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, 4));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 4).proxy_for_count);
  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 4));
}

CASE_TEST(atapp_topology_change, keep_previous_route_when_rebind_would_cycle) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  // The registry forgets 4 immediately, but the connector retains 4 -> 2 until its topology timeout.
  auto connector = root.get_atbus_connector();
  delete_topology_peer(root, 4);
  CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(connector, 4));
  put_topology_peer(root, 2, 4);
  CASE_EXPECT_EQ(2u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(0u, atapp::test_access::proxy_bus_id(connector, 2));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, 4).proxy_for_count);
  put_topology_peer(root, 2, 3);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 2).proxy_for_count);
  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, replaced_proxy_waits_for_last_downstream_before_gc) {
  atapp::app root;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;
  auto connector = root.get_atbus_connector();
  root.remove_endpoint(4);
  CASE_EXPECT_TRUE(root.mutable_endpoint(make_downstream_discovery(4)) != nullptr);
  auto active = root.mutable_endpoint(make_downstream_discovery(3));
  CASE_EXPECT_TRUE(active && active->has_connection_handle());
  if (!active) return;
  for (auto id : {3u, 4u}) {
    atapp::test_access::set_ready(connector, id);
  }
  root.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut,
                                        make_downstream_discovery(5, "downstream-3"));
  const auto deadline = active->get_gc_timepoint();
  atapp::test_access::set_sys_now(deadline);
  root.tick();
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, 4));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  root.remove_endpoint(4);
  CASE_EXPECT_TRUE(active->get_gc_timepoint() > deadline);
  atapp::test_access::set_sys_now(active->get_gc_timepoint());
  root.tick();
  CASE_EXPECT_TRUE(root.get_endpoint(3) == nullptr);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
}

CASE_TEST(atapp_topology_change, remove_proxy_endpoint_preserves_descendants) {
  atapp::app root;
  const bool ready = setup_passive_proxy_chain(root);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  auto connector = root.get_atbus_connector();
  auto active = root.mutable_endpoint(make_downstream_discovery(3));
  auto *leaf = root.get_endpoint(4);
  CASE_EXPECT_TRUE(active != nullptr && leaf != nullptr);
  if (active == nullptr || leaf == nullptr) return;
  CASE_EXPECT_TRUE(active->has_connection_handle() && leaf->has_connection_handle());
  const unsigned char payload[] = "retry";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, root.send_message(4, 99, data));
  CASE_EXPECT_EQ(1u, leaf->get_pending_message_count());
  const auto retry = atapp::test_access::handle_info(connector, 3);
  CASE_EXPECT_TRUE(retry.timer_handle.expired());
  root.remove_endpoint(3);
  CASE_EXPECT_TRUE(root.get_endpoint(3) == nullptr);
  CASE_EXPECT_FALSE(active->has_connection_handle());
  CASE_EXPECT_TRUE(retry.timer_handle.expired());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_TRUE(root.get_endpoint(4) == leaf);
  if (root.get_endpoint(4) != leaf) return;
  CASE_EXPECT_TRUE(leaf->has_connection_handle());
  CASE_EXPECT_EQ(1u, leaf->get_pending_message_count());

  // Both sends reuse the physical binding to 3 and the queue of 4.
  CASE_EXPECT_EQ(0, root.send_message(leaf->get_name(), 100, data));
  CASE_EXPECT_EQ(3u, atapp::test_access::proxy_bus_id(connector, 4));
  CASE_EXPECT_EQ(2u, leaf->get_pending_message_count());
  CASE_EXPECT_EQ(0, root.send_message(leaf->get_discovery(), 101, data));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, 3).proxy_for_count);
  CASE_EXPECT_EQ(3u, leaf->get_pending_message_count());

  root.remove_endpoint(4);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 4));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 2));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, 3));
  CASE_EXPECT_TRUE(retry.timer_handle.expired());
}
#endif

// ============================================================
// D.1: topology_change_new_upstream_not_connected
// update_topology_peer switches to new upstream; new upstream has discovery
// but bus connection not yet established. After pump, connection establishes
// and message delivered through new upstream.
// ============================================================
CASE_TEST(atapp_topology_change, topology_change_new_upstream_not_connected) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "test_access::proxy_bus_id() only available in Debug builds, skip"
                  << '\n';
  return;
#else
  reset_topo_test_context();

  std::string conf1 = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  std::string conf2 = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  std::string conf3 = get_topo_test_conf_path("atapp_test_topo_3.yaml");
  std::string conf4 = get_topo_test_conf_path("atapp_test_topo_4.yaml");

  if (check_topo_and_skip_if_missing(conf1)) return;
  if (check_topo_and_skip_if_missing(conf2)) return;
  if (check_topo_and_skip_if_missing(conf3)) return;
  if (check_topo_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app target;

  // ---- Phase 1: old_upstream(0x402) alive, send works ----
  {
    atframework::atapp::app old_upstream;
    const char *args_up[] = {"old_upstream", "-c", conf2.c_str(), "start"};
    CASE_EXPECT_EQ(0, old_upstream.init(nullptr, 4, args_up, nullptr));

    const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
    CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));

    const char *args4[] = {"target", "-c", conf4.c_str(), "start"};
    CASE_EXPECT_EQ(0, target.init(nullptr, 4, args4, nullptr));

    // Wait for bus connections
    pump_apps_until(
        [&]() {
          auto b1 = node1.get_bus_node();
          auto bt = target.get_bus_node();
          return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
        },
        std::chrono::seconds(8), old_upstream, node1, target);

    // Inject discovery, setup topology, create endpoints
    atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1d, upd, td;
    inject_3node_discovery(node1, old_upstream, target, n1d, upd, td);
    setup_3node_topology(node1, old_upstream, target);
    create_3node_endpoints(node1, old_upstream, target, n1d, upd, td);

    // Wait for target handle ready on node1
    pump_apps_until(
        [&]() {
          auto *ep = node1.get_endpoint(target.get_app_id());
          return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
        },
        std::chrono::seconds(8), old_upstream, node1, target);

    // Verify message via old upstream
    setup_receive_callback(target, "D.1");
    CASE_EXPECT_EQ(0, send_test_message(node1, target.get_app_id(), "via-old-upstream-D1"));

    pump_apps_until([&]() { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8),
                    old_upstream, node1, target);
    CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);
    if (!g_topo_test_ctx.received_messages.empty()) {
      CASE_EXPECT_EQ("via-old-upstream-D1", g_topo_test_ctx.received_messages[0]);
    }

    // old_upstream destructs → releases :21902
  }

  // Let node1 and target process disconnect events
  for (int i = 0; i < 20; ++i) {
    node1.run_noblock();
    target.run_noblock();
    CASE_THREAD_SLEEP_MS(10);
  }

  // ---- Phase 2: new_upstream(0x403) starts on :21902 ----
  // DO NOT pump yet — bus connection not established
  atframework::atapp::app new_upstream;
  const char *args3[] = {"new_upstream", "-c", conf3.c_str(), "start"};
  CASE_EXPECT_EQ(0, new_upstream.init(nullptr, 4, args3, nullptr));

  // Create discovery for new_upstream
  auto new_up_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto node1_disc2 = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto target_disc2 = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  {
    atapp::protocol::atapp_discovery info;
    new_upstream.pack(info);
    new_up_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    node1.pack(info);
    node1_disc2->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    target.pack(info);
    target_disc2->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }

  // Inject discovery on all nodes
  node1.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  target.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(node1_disc2);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(target_disc2);

  atapp::test_access::put_siblings(new_upstream, node1, target);

  // Create endpoints for new_upstream
  CASE_EXPECT_TRUE(node1.mutable_endpoint(new_up_disc));
  CASE_EXPECT_TRUE(new_upstream.mutable_endpoint(node1_disc2));
  CASE_EXPECT_TRUE(new_upstream.mutable_endpoint(target_disc2));
  CASE_EXPECT_TRUE(target.mutable_endpoint(new_up_disc));

  auto n1_conn = node1.get_atbus_connector();

  // Now pump — bus auto-reconnects to :21902 (new_upstream)
  if (n1_conn) {
    CASE_EXPECT_FALSE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(n1_conn, target.get_app_id()).dirty);
  }
  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto bt = target.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), new_upstream, node1, target);

  // Send via new upstream
  reset_topo_test_context();
  setup_receive_callback(target, "D.1");
  CASE_EXPECT_EQ(0, send_test_message(node1, target.get_app_id(), "via-new-upstream-D1"));
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
  CASE_EXPECT_EQ(new_upstream.get_app_id(), atapp::test_access::proxy_bus_id(n1_conn, target.get_app_id()));
  pump_apps_until([&]() { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8), new_upstream,
                  node1, target);

  CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);
  if (!g_topo_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("via-new-upstream-D1", g_topo_test_ctx.received_messages[0]);
  }
  if (!g_topo_test_ctx.received_direct_source_ids.empty()) {
    CASE_EXPECT_EQ(new_upstream.get_app_id(), g_topo_test_ctx.received_direct_source_ids[0]);
  }
#endif
}

// ============================================================
// D.2: topology_change_new_upstream_already_connected
// update_topology_peer switches to new upstream; new upstream already
// connected as bus endpoint → seamless switch, handle stays ready.
// ============================================================
CASE_TEST(atapp_topology_change, topology_change_new_upstream_already_connected) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "test_access::proxy_bus_id() only available in Debug builds, skip"
                  << '\n';
  return;
#else
  reset_topo_test_context();

  std::string conf1 = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  std::string conf2 = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  std::string conf3 = get_topo_test_conf_path("atapp_test_topo_3.yaml");
  std::string conf4 = get_topo_test_conf_path("atapp_test_topo_4.yaml");

  if (check_topo_and_skip_if_missing(conf1)) return;
  if (check_topo_and_skip_if_missing(conf2)) return;
  if (check_topo_and_skip_if_missing(conf3)) return;
  if (check_topo_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app target;
  uint64_t old_upstream_id = 0;

  // ---- Phase 1: old_upstream(0x402) alive, send works ----
  {
    atframework::atapp::app old_upstream;
    const char *args_up[] = {"old_upstream", "-c", conf2.c_str(), "start"};
    CASE_EXPECT_EQ(0, old_upstream.init(nullptr, 4, args_up, nullptr));
    old_upstream_id = old_upstream.get_app_id();

    const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
    CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));

    const char *args4[] = {"target", "-c", conf4.c_str(), "start"};
    CASE_EXPECT_EQ(0, target.init(nullptr, 4, args4, nullptr));

    pump_apps_until(
        [&]() {
          auto b1 = node1.get_bus_node();
          auto bt = target.get_bus_node();
          return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
        },
        std::chrono::seconds(8), old_upstream, node1, target);

    atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1d, upd, td;
    inject_3node_discovery(node1, old_upstream, target, n1d, upd, td);
    setup_3node_topology(node1, old_upstream, target);
    create_3node_endpoints(node1, old_upstream, target, n1d, upd, td);

    pump_apps_until(
        [&]() {
          auto *ep = node1.get_endpoint(target.get_app_id());
          return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
        },
        std::chrono::seconds(8), old_upstream, node1, target);

    setup_receive_callback(target, "D.2");
    CASE_EXPECT_EQ(0, send_test_message(node1, target.get_app_id(), "before-switch-D2"));

    pump_apps_until([&]() { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8),
                    old_upstream, node1, target);
    CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);
    if (!g_topo_test_ctx.received_messages.empty()) {
      CASE_EXPECT_EQ("before-switch-D2", g_topo_test_ctx.received_messages[0]);
    }
    CASE_MSG_INFO() << "D.2: Phase 1 done, direct_source=0x" << std::hex << old_upstream_id << std::dec << '\n';
  }

  // Process disconnect events
  for (int i = 0; i < 10; ++i) {
    node1.run_noblock();
    target.run_noblock();
    CASE_THREAD_SLEEP_MS(10);
  }

  // ---- Phase 2: new_upstream(0x403) starts on :21902, pump FIRST to establish bus ----
  atframework::atapp::app new_upstream;
  const char *args3[] = {"new_upstream", "-c", conf3.c_str(), "start"};
  CASE_EXPECT_EQ(0, new_upstream.init(nullptr, 4, args3, nullptr));

  // Pump first — bus auto-reconnects to :21902 which is now new_upstream(0x403)
  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto bt = target.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), new_upstream, node1, target);

  // Verify reconnected to 0x403
  {
    auto b1 = node1.get_bus_node();
    if (b1 && b1->get_upstream_endpoint()) {
      CASE_EXPECT_EQ(new_upstream.get_app_id(), b1->get_upstream_endpoint()->get_id());
    }
  }

  // Now inject discovery and update topology — bus already connected
  auto new_up_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto node1_disc2 = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto target_disc2 = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  {
    atapp::protocol::atapp_discovery info;
    new_upstream.pack(info);
    new_up_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    node1.pack(info);
    node1_disc2->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    target.pack(info);
    target_disc2->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }

  node1.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  target.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(node1_disc2);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(target_disc2);

  atapp::test_access::put_siblings(new_upstream, node1, target);

  CASE_EXPECT_TRUE(node1.mutable_endpoint(new_up_disc));
  CASE_EXPECT_TRUE(new_upstream.mutable_endpoint(node1_disc2));
  CASE_EXPECT_TRUE(new_upstream.mutable_endpoint(target_disc2));
  CASE_EXPECT_TRUE(target.mutable_endpoint(new_up_disc));

  auto n1_conn = node1.get_atbus_connector();

  // The bus is available, but the idle target still owns its previous route.
  CASE_EXPECT_TRUE(node1.get_endpoint(target.get_app_id()) != nullptr);
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(n1_conn, target.get_app_id()).dirty);

  // Send via new upstream — should work seamlessly
  reset_topo_test_context();
  setup_receive_callback(target, "D.2");
  CASE_EXPECT_EQ(0, send_test_message(node1, target.get_app_id(), "after-switch-D2"));
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
  CASE_EXPECT_EQ(new_upstream.get_app_id(), atapp::test_access::proxy_bus_id(n1_conn, target.get_app_id()));
  pump_apps_until([&]() { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8), new_upstream,
                  node1, target);

  CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);
  if (!g_topo_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("after-switch-D2", g_topo_test_ctx.received_messages[0]);
  }
  if (!g_topo_test_ctx.received_direct_source_ids.empty()) {
    CASE_EXPECT_EQ(new_upstream.get_app_id(), g_topo_test_ctx.received_direct_source_ids[0]);
  }
#endif
}

// ============================================================
// D.3: topology_change_discovery_missing_then_arrive
// update_topology_peer to new upstream, but new upstream has no discovery
// yet → kWaitForDiscoveryToConnect. Then discovery arrives → reconnect.
// ============================================================
CASE_TEST(atapp_topology_change, topology_change_discovery_missing_then_arrive) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "test_access::proxy_bus_id() only available in Debug builds, skip"
                  << '\n';
  return;
#else
  reset_topo_test_context();

  std::string conf1 = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  std::string conf2 = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  std::string conf3 = get_topo_test_conf_path("atapp_test_topo_3.yaml");
  std::string conf4 = get_topo_test_conf_path("atapp_test_topo_4.yaml");

  if (check_topo_and_skip_if_missing(conf1)) return;
  if (check_topo_and_skip_if_missing(conf2)) return;
  if (check_topo_and_skip_if_missing(conf3)) return;
  if (check_topo_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app target;
  atframework::atapp::app_id_t old_upstream_id = 0;

  // ---- Phase 1: old_upstream(0x402) alive ----
  {
    atframework::atapp::app old_upstream;
    const char *args_up[] = {"old_upstream", "-c", conf2.c_str(), "start"};
    CASE_EXPECT_EQ(0, old_upstream.init(nullptr, 4, args_up, nullptr));
    old_upstream_id = old_upstream.get_app_id();

    const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
    CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));

    const char *args4[] = {"target", "-c", conf4.c_str(), "start"};
    CASE_EXPECT_EQ(0, target.init(nullptr, 4, args4, nullptr));

    pump_apps_until(
        [&]() {
          auto b1 = node1.get_bus_node();
          auto bt = target.get_bus_node();
          return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
        },
        std::chrono::seconds(8), old_upstream, node1, target);

    atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1d, upd, td;
    inject_3node_discovery(node1, old_upstream, target, n1d, upd, td);
    setup_3node_topology(node1, old_upstream, target);
    create_3node_endpoints(node1, old_upstream, target, n1d, upd, td);

    pump_apps_until(
        [&]() {
          auto *ep = node1.get_endpoint(target.get_app_id());
          return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
        },
        std::chrono::seconds(8), old_upstream, node1, target);
  }

  // Process disconnect events
  for (int i = 0; i < 10; ++i) {
    node1.run_noblock();
    target.run_noblock();
    CASE_THREAD_SLEEP_MS(10);
  }

  // Verify degraded state: bus lost upstream endpoint
  {
    auto b1 = node1.get_bus_node();
    CASE_EXPECT_TRUE(b1 != nullptr);
    if (b1) {
      CASE_EXPECT_TRUE(b1->get_upstream_endpoint() == nullptr);
    }
  }
  auto n1_conn = node1.get_atbus_connector();
  if (n1_conn) {
    // Removing the old upstream starts the topology cleanup timer.
    atapp::test_access::delete_topology_peer(node1, old_upstream_id);
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_conn, old_upstream_id));
  }

  // ---- Phase 2: new_upstream(0x403) starts, pump until bus connected ----
  atframework::atapp::app new_upstream;
  const char *args3[] = {"new_upstream", "-c", conf3.c_str(), "start"};
  CASE_EXPECT_EQ(0, new_upstream.init(nullptr, 4, args3, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto bt = target.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), new_upstream, node1, target);

  // The new upstream has topology but no discovery yet.
  atapp::test_access::put_siblings(new_upstream, node1, target);

  CASE_EXPECT_FALSE(atapp::test_access::has_handle(n1_conn, new_upstream.get_app_id()));
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(n1_conn, target.get_app_id()).dirty);

  // Send message — should go to pending (handle not ready)
  setup_receive_callback(target, "D.3");
  send_test_message(node1, target.get_app_id(), "discovery-delayed-D3");
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(n1_conn, new_upstream.get_app_id()));
  CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(n1_conn, new_upstream.get_app_id()));
  // Tick to verify pending
  for (int i = 0; i < 32; ++i) {
    node1.tick();
  }
  CASE_EXPECT_EQ(0, g_topo_test_ctx.received_message_count);
  CASE_MSG_INFO() << "D.3: received after tick (no discovery)=" << g_topo_test_ctx.received_message_count << '\n';

  // A discovery PUT wakes the waiting queue for route selection on its next retry.
  auto new_up_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto node1_disc2 = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto target_disc2 = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  {
    atapp::protocol::atapp_discovery info;
    new_upstream.pack(info);
    new_up_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    node1.pack(info);
    node1_disc2->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    target.pack(info);
    target_disc2->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }

  // Inject discovery for new_upstream on all nodes
  node1.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  target.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(node1_disc2);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(target_disc2);

  // Create endpoints for new_upstream
  CASE_EXPECT_TRUE(node1.mutable_endpoint(new_up_disc));
  CASE_EXPECT_TRUE(new_upstream.mutable_endpoint(node1_disc2));
  CASE_EXPECT_TRUE(new_upstream.mutable_endpoint(target_disc2));
  CASE_EXPECT_TRUE(target.mutable_endpoint(new_up_disc));

  // Pump — discovery arrived, connection should establish
  pump_apps_until([&]() { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8), new_upstream,
                  node1, target);

  CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);
  if (!g_topo_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("discovery-delayed-D3", g_topo_test_ctx.received_messages[0]);
  }
  if (!g_topo_test_ctx.received_direct_source_ids.empty()) {
    CASE_EXPECT_EQ(new_upstream.get_app_id(), g_topo_test_ctx.received_direct_source_ids[0]);
  }

  // The new upstream handle has no topology deadline.
  if (n1_conn) {
    CASE_EXPECT_TRUE(atapp::test_access::has_handle(n1_conn, new_upstream.get_app_id()));
    CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(n1_conn, new_upstream.get_app_id()));
  }
#endif
}

// ============================================================
// D.4: topology_change_discovery_timeout_cleanup
// update_topology_peer to new upstream with no discovery →
// set_sys_now to timeout → handle removed → pending fails.
// ============================================================
CASE_TEST(atapp_topology_change, topology_change_discovery_timeout_cleanup) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_topo_test_context();

  std::string conf1 = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  std::string conf2 = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  std::string conf4 = get_topo_test_conf_path("atapp_test_topo_4.yaml");

  if (check_topo_and_skip_if_missing(conf1)) return;
  if (check_topo_and_skip_if_missing(conf2)) return;
  if (check_topo_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app target;
  atframework::atapp::app_id_t old_upstream_id = 0;

  // Phase 1: old_upstream alive, connect, setup, then destruct
  {
    atframework::atapp::app old_upstream;
    const char *args_up[] = {"old_upstream", "-c", conf2.c_str(), "start"};
    CASE_EXPECT_EQ(0, old_upstream.init(nullptr, 4, args_up, nullptr));
    old_upstream_id = old_upstream.get_app_id();

    const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
    CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));

    const char *args4[] = {"target", "-c", conf4.c_str(), "start"};
    CASE_EXPECT_EQ(0, target.init(nullptr, 4, args4, nullptr));

    pump_apps_until(
        [&]() {
          auto b1 = node1.get_bus_node();
          auto bt = target.get_bus_node();
          return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
        },
        std::chrono::seconds(8), old_upstream, node1, target);

    atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1d, upd, td;
    inject_3node_discovery(node1, old_upstream, target, n1d, upd, td);
    setup_3node_topology(node1, old_upstream, target);
    create_3node_endpoints(node1, old_upstream, target, n1d, upd, td);

    pump_apps_until(
        [&]() {
          auto *ep = node1.get_endpoint(target.get_app_id());
          return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
        },
        std::chrono::seconds(8), old_upstream, node1, target);
  }

  // Process disconnect
  for (int i = 0; i < 10; ++i) {
    node1.run_noblock();
    target.run_noblock();
    CASE_THREAD_SLEEP_MS(10);
  }

  // Sync jiffies timer
  node1.tick();

  // Verify degraded state: bus lost upstream endpoint
  {
    auto b1 = node1.get_bus_node();
    CASE_EXPECT_TRUE(b1 != nullptr);
    if (b1) {
      CASE_EXPECT_TRUE(b1->get_upstream_endpoint() == nullptr);
    }
  }
  auto n1_conn = node1.get_atbus_connector();
  if (n1_conn) {
    // Removing the old upstream starts the topology cleanup timer.
    atapp::test_access::delete_topology_peer(node1, old_upstream_id);
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_conn, old_upstream_id));
  }

  // Move the target to an upstream that has not published its own topology yet.
  atapp::test_access::put_topology_peer(node1, target.get_app_id(), 0x403);
  if (n1_conn) {
    // Verify: bus still has no upstream, old upstream still flagged
    {
      auto b1 = node1.get_bus_node();
      CASE_EXPECT_TRUE(b1 != nullptr);
      if (b1) {
        CASE_EXPECT_TRUE(b1->get_upstream_endpoint() == nullptr);
      }
    }
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_conn, old_upstream_id));
  }

  // Send message → pending (handle unready)
  setup_forward_response_callback(node1, "D.4");
  setup_receive_callback(target, "D.4");
  send_test_message(node1, target.get_app_id(), "will-timeout-D4");

  // Without a route, the queued message times out with EN_ATBUS_ERR_NODE_TIMEOUT.
  auto now = atframework::atapp::app::get_sys_now();

  for (int i = 1; i <= 1000; ++i) {
    atframework::atapp::test_access::set_sys_now(now + std::chrono::milliseconds(i * 50));
    node1.tick();
    if (g_topo_test_ctx.forward_response_count > 0) {
      CASE_MSG_INFO() << "D.4: forward response after " << i * 50 << "ms" << '\n';
      break;
    }
  }

  // Verify: pending message failed with timeout, never delivered
  CASE_EXPECT_GT(g_topo_test_ctx.forward_response_count, 0);
  CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_topo_test_ctx.last_forward_response_error);
  CASE_EXPECT_EQ(0, g_topo_test_ctx.received_message_count);

  // Restore system time
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
}

// ============================================================
// D.5: topology_lost_recover_before_timeout
// A topology PUT before the deadline cancels cleanup and restores communication.
// ============================================================
CASE_TEST(atapp_topology_change, topology_lost_recover_before_timeout) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_topo_test_context();

  std::string conf1 = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  std::string conf2 = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  std::string conf4 = get_topo_test_conf_path("atapp_test_topo_4.yaml");

  if (check_topo_and_skip_if_missing(conf1)) return;
  if (check_topo_and_skip_if_missing(conf2)) return;
  if (check_topo_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app old_upstream;
  atframework::atapp::app target;

  const char *args_up[] = {"old_upstream", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, old_upstream.init(nullptr, 4, args_up, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args4[] = {"target", "-c", conf4.c_str(), "start"};
  CASE_EXPECT_EQ(0, target.init(nullptr, 4, args4, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto bt = target.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1d, upd, td;
  inject_3node_discovery(node1, old_upstream, target, n1d, upd, td);
  setup_3node_topology(node1, old_upstream, target);
  create_3node_endpoints(node1, old_upstream, target, n1d, upd, td);

  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(target.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  setup_receive_callback(target, "D.5");

  // Send before topology loss — should work
  CASE_EXPECT_EQ(0, send_test_message(node1, target.get_app_id(), "before-loss-D5"));
  pump_apps_until([&]() { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8), old_upstream,
                  node1, target);
  CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);

  // Sync jiffies timer
  node1.tick();

  // Verify handle is ready before removal
  if (n1_conn) {
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
    CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(n1_conn, target.get_app_id()));
  }

  // Removing the target starts the topology cleanup timer.
  if (n1_conn) {
    atapp::test_access::delete_topology_peer(node1, target.get_app_id());
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_conn, target.get_app_id()));
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
  }

  // Advance time partially (10s < 32s timeout)
  auto now = atframework::atapp::app::get_sys_now();
  atframework::atapp::test_access::set_sys_now(now + std::chrono::seconds(10));
  node1.tick();

  // The handle and its topology deadline survive until PUT.
  if (n1_conn) {
    CASE_EXPECT_TRUE(atapp::test_access::has_handle(n1_conn, target.get_app_id()));
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_conn, target.get_app_id()));
  }

  // Restore topology before the deadline to cancel cleanup.
  if (n1_conn) {
    atapp::test_access::put_topology_peer(node1, target.get_app_id(), old_upstream.get_app_id());
    CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(n1_conn, target.get_app_id()));
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
    CASE_EXPECT_EQ(old_upstream.get_app_id(), atapp::test_access::proxy_bus_id(n1_conn, target.get_app_id()));
  }

  // Restore time
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());

  // Send again — should still work
  CASE_EXPECT_EQ(0, send_test_message(node1, target.get_app_id(), "after-restore-D5"));
  pump_apps_until([&]() { return g_topo_test_ctx.received_message_count >= 2; }, std::chrono::seconds(8), old_upstream,
                  node1, target);

  CASE_EXPECT_EQ(2, g_topo_test_ctx.received_message_count);
  if (g_topo_test_ctx.received_messages.size() >= 2) {
    CASE_EXPECT_EQ("before-loss-D5", g_topo_test_ctx.received_messages[0]);
    CASE_EXPECT_EQ("after-restore-D5", g_topo_test_ctx.received_messages[1]);
  }
#endif
}

// ============================================================
// D.6: topology_lost_timeout_cleanup
// remove_topology_peer → set_sys_now past lost_topology_timeout →
// handle force-removed → pending message fails.
// ============================================================
CASE_TEST(atapp_topology_change, topology_lost_timeout_cleanup) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_topo_test_context();

  std::string conf1 = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  std::string conf2 = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  std::string conf4 = get_topo_test_conf_path("atapp_test_topo_4.yaml");

  if (check_topo_and_skip_if_missing(conf1)) return;
  if (check_topo_and_skip_if_missing(conf2)) return;
  if (check_topo_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app old_upstream;
  atframework::atapp::app target;

  const char *args_up[] = {"old_upstream", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, old_upstream.init(nullptr, 4, args_up, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args4[] = {"target", "-c", conf4.c_str(), "start"};
  CASE_EXPECT_EQ(0, target.init(nullptr, 4, args4, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto bt = target.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1d, upd, td;
  inject_3node_discovery(node1, old_upstream, target, n1d, upd, td);
  setup_3node_topology(node1, old_upstream, target);
  create_3node_endpoints(node1, old_upstream, target, n1d, upd, td);

  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(target.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);

  // Sync jiffies timer
  node1.tick();

  // Verify handle is ready before removal
  if (n1_conn) {
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
  }

  // Removing the target starts the topology cleanup timer.
  if (n1_conn) {
    atapp::test_access::delete_topology_peer(node1, target.get_app_id());
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_conn, target.get_app_id()));
    CASE_EXPECT_TRUE(atapp::test_access::has_handle(n1_conn, target.get_app_id()));
  }

  if (n1_conn) {
    CASE_EXPECT_EQ(0, old_upstream.get_bus_node()->disconnect(node1.get_app_id()));
    CASE_EXPECT_EQ(0, node1.get_bus_node()->disconnect(old_upstream.get_app_id()));
    CASE_EXPECT_FALSE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
  }

  // Send message → pending
  setup_forward_response_callback(node1, "D.6");
  send_test_message(node1, target.get_app_id(), "will-fail-D6");

  // Advance time past lost_topology_timeout (32s)
  auto now = atframework::atapp::app::get_sys_now();
  bool handle_removed = false;

  for (int i = 1; i <= 1000; ++i) {
    atframework::atapp::test_access::set_sys_now(now + std::chrono::milliseconds(i * 50));
    node1.tick();
    if (!handle_removed && n1_conn && !atapp::test_access::has_handle(n1_conn, target.get_app_id())) {
      handle_removed = true;
      CASE_MSG_INFO() << "D.6: handle removed after " << i * 50 << "ms" << '\n';
    }
    if (handle_removed && g_topo_test_ctx.forward_response_count > 0) {
      break;
    }
  }

  CASE_EXPECT_TRUE(handle_removed);
  CASE_EXPECT_EQ(1, g_topo_test_ctx.forward_response_count);
  if (g_topo_test_ctx.forward_response_count > 0) {
    CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_topo_test_ctx.last_forward_response_error);
  }

  // After GC timeout, endpoint should be cleaned up
  atframework::atapp::test_access::set_sys_now(now + std::chrono::seconds(200));
  node1.tick();

  auto *ep_t = node1.get_endpoint(target.get_app_id());
  CASE_EXPECT_TRUE(!ep_t);

  // Restore system time
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
}

// ============================================================
// D.7: topology_lost_ready_handle_force_remove
// Ready handle with a topology deadline → set_sys_now past timeout →
// handle force-removed despite being ready (safety net mechanism).
// ============================================================
CASE_TEST(atapp_topology_change, topology_lost_ready_handle_force_remove) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_topo_test_context();

  std::string conf1 = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  std::string conf2 = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  std::string conf4 = get_topo_test_conf_path("atapp_test_topo_4.yaml");

  if (check_topo_and_skip_if_missing(conf1)) return;
  if (check_topo_and_skip_if_missing(conf2)) return;
  if (check_topo_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app old_upstream;
  atframework::atapp::app target;

  const char *args_up[] = {"old_upstream", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, old_upstream.init(nullptr, 4, args_up, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args4[] = {"target", "-c", conf4.c_str(), "start"};
  CASE_EXPECT_EQ(0, target.init(nullptr, 4, args4, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto bt = target.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1d, upd, td;
  inject_3node_discovery(node1, old_upstream, target, n1d, upd, td);
  setup_3node_topology(node1, old_upstream, target);
  create_3node_endpoints(node1, old_upstream, target, n1d, upd, td);

  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(target.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);

  // Verify handle is ready
  if (n1_conn) {
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
  }

  // Sync jiffies timer
  node1.tick();

  // DELETE marks the route dirty. Readiness is rechecked lazily before the next send.
  if (n1_conn) {
    atapp::test_access::delete_topology_peer(node1, target.get_app_id());
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_conn, target.get_app_id()));
    // The cached Ready bit does not authorize sends on the dirty route.
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
    CASE_MSG_INFO() << "D.7: DELETE, cached ready=" << atapp::test_access::is_ready(n1_conn, target.get_app_id())
                    << '\n';
  }

  // Advance time past lost_topology_timeout (32s)
  auto now = atframework::atapp::app::get_sys_now();
  bool handle_removed = false;

  for (int i = 1; i <= 1000; ++i) {
    atframework::atapp::test_access::set_sys_now(now + std::chrono::milliseconds(i * 50));
    node1.tick();
    if (!handle_removed && n1_conn && !atapp::test_access::has_handle(n1_conn, target.get_app_id())) {
      handle_removed = true;
      CASE_MSG_INFO() << "D.7: handle removed after " << i * 50 << "ms" << '\n';
      break;
    }
  }

  CASE_EXPECT_TRUE(handle_removed);
  CASE_MSG_INFO() << "D.7: handle_removed=" << handle_removed << '\n';

  // Restore system time
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
}

// ============================================================
// D.8: topology_same_upstream_noop
// An unchanged parent does not trigger an immediate dial or change readiness.
// ============================================================
CASE_TEST(atapp_topology_change, topology_same_upstream_noop) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "Debug-only APIs needed, skip" << '\n';
  return;
#else
  reset_topo_test_context();

  std::string conf1 = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  std::string conf2 = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  std::string conf4 = get_topo_test_conf_path("atapp_test_topo_4.yaml");

  if (check_topo_and_skip_if_missing(conf1)) return;
  if (check_topo_and_skip_if_missing(conf2)) return;
  if (check_topo_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app old_upstream;
  atframework::atapp::app target;

  const char *args_up[] = {"old_upstream", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, old_upstream.init(nullptr, 4, args_up, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args4[] = {"target", "-c", conf4.c_str(), "start"};
  CASE_EXPECT_EQ(0, target.init(nullptr, 4, args4, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto bt = target.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1d, upd, td;
  inject_3node_discovery(node1, old_upstream, target, n1d, upd, td);
  setup_3node_topology(node1, old_upstream, target);
  create_3node_endpoints(node1, old_upstream, target, n1d, upd, td);

  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(target.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);

  // Verify state before: handle is ready with proxy == old_upstream
  if (n1_conn) {
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
    CASE_EXPECT_EQ(old_upstream.get_app_id(), atapp::test_access::proxy_bus_id(n1_conn, target.get_app_id()));
    CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(n1_conn, target.get_app_id()));
  }

  // An unchanged PUT is filtered by discovery.
  atapp::test_access::put_topology_peer(node1, target.get_app_id(), old_upstream.get_app_id());

  // Verify state unchanged after same-upstream update
  if (n1_conn) {
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
    CASE_EXPECT_EQ(old_upstream.get_app_id(), atapp::test_access::proxy_bus_id(n1_conn, target.get_app_id()));
    CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(n1_conn, target.get_app_id()));
  }

  // Verify message still works
  setup_receive_callback(target, "D.8");
  CASE_EXPECT_EQ(0, send_test_message(node1, target.get_app_id(), "same-upstream-D8"));
  pump_apps_until([&]() { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8), old_upstream,
                  node1, target);
  CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);
  if (!g_topo_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("same-upstream-D8", g_topo_test_ctx.received_messages[0]);
  }
#endif
}

// ============================================================
// D.9: topology_proxy_in_new_upstream_path
// update_topology_peer where current proxy_bus_id is still on the
// new upstream's chain → no recalculation, keep existing proxy.
// ============================================================
CASE_TEST(atapp_topology_change, topology_proxy_in_new_upstream_path) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "Debug-only APIs needed, skip" << '\n';
  return;
#else
  reset_topo_test_context();

  std::string conf1 = get_topo_test_conf_path("atapp_test_topo_1.yaml");
  std::string conf2 = get_topo_test_conf_path("atapp_test_topo_2.yaml");
  std::string conf4 = get_topo_test_conf_path("atapp_test_topo_4.yaml");

  if (check_topo_and_skip_if_missing(conf1)) return;
  if (check_topo_and_skip_if_missing(conf2)) return;
  if (check_topo_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app old_upstream;
  atframework::atapp::app target;

  const char *args_up[] = {"old_upstream", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, old_upstream.init(nullptr, 4, args_up, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args4[] = {"target", "-c", conf4.c_str(), "start"};
  CASE_EXPECT_EQ(0, target.init(nullptr, 4, args4, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto bt = target.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && bt && bt->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1d, upd, td;
  inject_3node_discovery(node1, old_upstream, target, n1d, upd, td);
  setup_3node_topology(node1, old_upstream, target);
  create_3node_endpoints(node1, old_upstream, target, n1d, upd, td);

  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(target.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), old_upstream, node1, target);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);

  // Current proxy for target should be old_upstream(0x402)
  if (n1_conn) {
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
    CASE_EXPECT_EQ(old_upstream.get_app_id(), atapp::test_access::proxy_bus_id(n1_conn, target.get_app_id()));
  }

  // Insert an intermediate hop while keeping the same physical upstream.
  atapp::test_access::put_topology_peer(node1, 0x405, old_upstream.get_app_id());
  atapp::test_access::put_topology_peer(node1, target.get_app_id(), 0x405);

  // Proxy should be unchanged (still old_upstream 0x402)
  if (n1_conn) {
    CASE_EXPECT_EQ(old_upstream.get_app_id(), atapp::test_access::proxy_bus_id(n1_conn, target.get_app_id()));
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, target.get_app_id()));
    CASE_EXPECT_FALSE(atapp::test_access::has_lost_topology(n1_conn, target.get_app_id()));
  }

  // Verify message still works through old proxy
  setup_receive_callback(target, "D.9");
  CASE_EXPECT_EQ(0, send_test_message(node1, target.get_app_id(), "proxy-in-path-D9"));
  pump_apps_until([&]() { return g_topo_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8), old_upstream,
                  node1, target);
  CASE_EXPECT_EQ(1, g_topo_test_ctx.received_message_count);
  if (!g_topo_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("proxy-in-path-D9", g_topo_test_ctx.received_messages[0]);
  }
#endif
}
