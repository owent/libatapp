// Copyright 2026 atframework
// Test E: Service discovery lifecycle & reconnect mechanism tests
//
// Topology: node1(0x501) --proxy--> upstream(0x503) <--proxy-- node2(0x502)
// allow_direct_connection: true → node1 and node2 are kSameUpstreamPeer
//
// E.1/E.2 exercise deferred discovery recovery and idle cleanup.
// E.3 verifies capped backoff. E.4/E.5 cover timer ordering during physical record cleanup.

#include <atframe/atapp.h>
#include <atframe/connectors/atapp_connector_atbus.h>
#include <atframe/modules/etcd_module.h>
#include <atframe/modules/service_discovery_module.h>
#include <detail/libatbus_error.h>

#include <common/file_system.h>

#include <gsl/util>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include "./atapp_test_access.h"
#include "frame/test_macros.h"

namespace {

#if !defined(NDEBUG)

struct discovery_test_context {
  int received_message_count = 0;
  std::vector<std::string> received_messages;
  std::vector<atframework::atapp::app_id_t> received_direct_source_ids;
};

static discovery_test_context g_disc_test_ctx;

static void reset_disc_test_context() {
  g_disc_test_ctx.received_message_count = 0;
  g_disc_test_ctx.received_messages.clear();
  g_disc_test_ctx.received_direct_source_ids.clear();
}

static std::string get_disc_test_conf_path(const char *filename) {
  std::string conf_path_base;
  atfw::util::file_system::dirname(__FILE__, 0, conf_path_base);
  return conf_path_base + "/" + filename;
}

static bool check_disc_and_skip_if_missing(const std::string &path) {
  if (!atfw::util::file_system::is_exist(path.c_str())) {
    CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << path << " not found, skip this test" << '\n';
    return true;
  }
  return false;
}

template <typename... Apps>
static void pump_apps_until(const std::function<bool()> &cond, std::chrono::seconds timeout, Apps &...apps) {
  auto start = atfw::util::time::time_utility::sys_now();
  auto end = start + timeout;
  while (!cond() && atfw::util::time::time_utility::sys_now() < end) {
    int dummy[] = {(apps.run_noblock(), 0)...};
    (void)dummy;
    CASE_THREAD_SLEEP_MS(1);
    atfw::util::time::time_utility::update();
  }
}

static void setup_receive_callback(atframework::atapp::app &target, const char *label) {
  target.set_evt_on_forward_request([label](atframework::atapp::app &,
                                            const atframework::atapp::app::message_sender_t &sender,
                                            const atframework::atapp::app::message_t &msg) {
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_disc_test_ctx.received_messages.emplace_back(received.data(), received.size());
    g_disc_test_ctx.received_direct_source_ids.push_back(sender.direct_source_id);
    ++g_disc_test_ctx.received_message_count;
    CASE_MSG_INFO() << label << ": received: " << received << ", direct_source=0x" << std::hex
                    << sender.direct_source_id << std::dec << '\n';
    return 0;
  });
}

static int send_test_message(atframework::atapp::app &from, atframework::atapp::app_id_t to, const char *data) {
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(data),
                                          static_cast<size_t>(strlen(data))};
  uint64_t seq = 0;
  return from.send_message(to, 100, msg_span, &seq);
}

// Setup 3-node topology and discovery for the E group
static void setup_discovery_test_env(atframework::atapp::app &node1, atframework::atapp::app &node2,
                                     atframework::atapp::app &upstream,
                                     atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> &n1_disc,
                                     atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> &n2_disc,
                                     atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> &up_disc) {
  atapp::test_access::put_siblings(upstream, node1, node2);

  // Create discovery nodes
  n1_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  n2_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  up_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();

  {
    atapp::protocol::atapp_discovery info;
    node1.pack(info);
    n1_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    node2.pack(info);
    n2_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  {
    atapp::protocol::atapp_discovery info;
    upstream.pack(info);
    up_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }

  // Add discovery to all apps
  atframework::atapp::app *apps[] = {&node1, &node2, &upstream};
  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> discs[] = {n1_disc, n2_disc, up_disc};
  for (auto *app : apps) {
    for (auto &disc : discs) {
      app->get_service_discovery_module()->get_global_discovery().add_node(disc);
    }
  }

  // Create endpoints for all pairs
  CASE_EXPECT_TRUE(node1.mutable_endpoint(n2_disc));
  CASE_EXPECT_TRUE(node1.mutable_endpoint(up_disc));
  CASE_EXPECT_TRUE(node2.mutable_endpoint(n1_disc));
  CASE_EXPECT_TRUE(node2.mutable_endpoint(up_disc));
  CASE_EXPECT_TRUE(upstream.mutable_endpoint(n1_disc));
  CASE_EXPECT_TRUE(upstream.mutable_endpoint(n2_disc));
}

// Use a malformed physical address to force a synchronous submission error without an external server.
static void fail_direct_route(atapp::app &source, atapp::app &peer, const atapp::etcd_discovery_node::ptr_t &disc) {
  auto info = disc->get_discovery_info();
  info.clear_listen();
  info.clear_gateways();
  info.add_listen("ipv4://:22002");
  disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  CASE_EXPECT_EQ(0, peer.get_bus_node()->disconnect(source.get_app_id()));
  CASE_EXPECT_EQ(0, source.get_bus_node()->disconnect(peer.get_app_id()));
  source.get_atbus_connector()->on_discovery_event(atapp::etcd_discovery_action_t::kPut, disc);
  CASE_EXPECT_EQ(0, send_test_message(source, peer.get_app_id(), "first"));
  const auto failed = atapp::test_access::handle_info(source.get_atbus_connector(), peer.get_app_id());
  CASE_EXPECT_EQ(1u, failed.reconnect_retry_times);
  CASE_EXPECT_FALSE(failed.dialing);
  CASE_EXPECT_TRUE(source.get_bus_node()->get_endpoint(peer.get_app_id()) == nullptr);
}

#endif

}  // namespace

#if !defined(NDEBUG)
CASE_TEST(atapp_discovery_reconnect, default_backoff_survives_address_changes) {
  using access = atapp::test_access;
  atapp::app source;
  auto restore = gsl::finally([] { access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const auto conf = get_disc_test_conf_path("atapp_test_0.yaml");
  const char *args[] = {"local", "-c", conf.c_str(), "start"};
  const auto result = source.init(nullptr, 4, args, nullptr);
  CASE_EXPECT_EQ(0, result);
  if (result != 0) {
    return;
  }
  const auto &config = source.get_origin_configure();
  CASE_EXPECT_EQ(2, config.bus().reconnect_start_interval().seconds());
  CASE_EXPECT_EQ(60, config.bus().reconnect_max_interval().seconds());
  CASE_EXPECT_EQ(8, config.timer().message_timeout().seconds());

  auto connector = source.get_atbus_connector();
  constexpr uint64_t kPeer = 2;
  access::put_topology_peer(source, kPeer, 0);
  auto node = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  atapp::protocol::atapp_discovery info;
  info.set_id(kPeer);
  info.set_name("unreachable");
  // Changing the rejected address tests synchronous failure without reusing a pending channel by address.
  info.add_listen("ipv4://:22000");
  node->copy_from(info, atapp::etcd_data_version(), 0);
  source.get_service_discovery_module()->get_global_discovery().add_node(node);
  auto start = atapp::app::get_sys_now();
  auto endpoint = source.mutable_endpoint(node);
  CASE_EXPECT_TRUE(endpoint != nullptr);
  if (!endpoint) {
    return;
  }
  size_t attempts = 0;
  for (int seconds : {2, 4, 8, 16, 32, 60, 60}) {
    const auto state = access::handle_info(connector, kPeer);
    ++attempts;
    CASE_EXPECT_EQ(attempts, state.attempts);
    CASE_EXPECT_FALSE(state.dialing);
    const auto delay = std::chrono::seconds(seconds);
    CASE_EXPECT_TRUE(state.reconnect_next_timepoint >= start + delay);
    CASE_EXPECT_TRUE(state.reconnect_next_timepoint <= atapp::app::get_sys_now() + delay);
    if (seconds == 16) {
      // Invalid intervals use the same 2s/60s defaults without touching this attempt's deadline.
      access::set_retry_intervals(source, 0, 0);
    }
    CASE_EXPECT_EQ(0, send_test_message(source, kPeer, "demand"));
    info.set_listen(0, "ipv4://:" + std::to_string(22000 + attempts));
    node->copy_from(info, atapp::etcd_data_version(), 0);
    connector->on_discovery_event(atapp::etcd_discovery_action_t::kPut, node);
    // Refresh demand well before expiry, including during capped intervals longer than the message TTL.
    start = state.reconnect_next_timepoint;
    if (start <= atapp::app::get_sys_now()) {
      return;
    }
    while (atapp::app::get_sys_now() + std::chrono::seconds(4) < start) {
      access::set_sys_now(atapp::app::get_sys_now() + std::chrono::seconds(4));
      source.tick();
      CASE_EXPECT_EQ(0, send_test_message(source, kPeer, "renew"));
    }
    const auto unchanged = access::handle_info(connector, kPeer);
    CASE_EXPECT_EQ(attempts, unchanged.attempts);
    CASE_EXPECT_TRUE(start == unchanged.reconnect_next_timepoint);
    access::set_sys_now(start);
    source.tick();
  }
  const auto capped = access::handle_info(connector, kPeer);
  CASE_EXPECT_EQ(5u, capped.reconnect_retry_times);
  CASE_EXPECT_EQ(8u, capped.attempts);
  access::set_sys_now(capped.reconnect_next_timepoint);
  source.tick();
  CASE_EXPECT_EQ(0u, endpoint->get_pending_message_count());
  CASE_EXPECT_FALSE(access::has_handle(connector, kPeer));
}

CASE_TEST(atapp_discovery_reconnect, remove_idle_proxy_waiting_for_discovery) {
  atapp::app local;
  const auto conf = get_disc_test_conf_path("atapp_test_discovery_3.yaml");
  const char *args[] = {"local", "-c", conf.c_str(), "start"};
  const int init_result = local.init(nullptr, 4, args, nullptr);
  CASE_EXPECT_EQ(0, init_result);
  if (init_result != 0) return;

  auto bus = local.get_bus_node();
  auto connector = local.get_atbus_connector();
  CASE_EXPECT_TRUE(bus != nullptr && connector != nullptr && bus->get_topology_registry() != nullptr);
  if (!bus || !connector || !bus->get_topology_registry()) return;

  // A simplex address cannot open the control channel. The next hop has no discovery entry yet.
  constexpr uint64_t proxy_id = 0x504;
  constexpr uint64_t target_id = 0x505;
  atapp::test_access::put_topology_peer(local, proxy_id, 0);
  atapp::test_access::put_topology_peer(local, target_id, proxy_id);
  auto &discovery = local.get_service_discovery_module()->get_global_discovery();
  auto target = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  atapp::protocol::atapp_discovery info;
  info.set_id(target_id);
  info.set_name("discovery-target");
  info.add_listen("shm://0x505");
  target->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  discovery.add_node(target);
  CASE_EXPECT_TRUE(local.mutable_endpoint(target) != nullptr);
  CASE_EXPECT_EQ(proxy_id, atapp::test_access::proxy_bus_id(connector, target_id));
  auto waiting = atapp::test_access::handle_info(connector, proxy_id);
  CASE_EXPECT_EQ(1u, waiting.proxy_for_count);
  CASE_EXPECT_TRUE(waiting.timer_handle.expired());
  CASE_EXPECT_EQ(0u, waiting.attempts);
  CASE_EXPECT_EQ(0u, waiting.reconnect_retry_times);
  CASE_EXPECT_TRUE(bus->get_endpoint(proxy_id) == nullptr);

  local.remove_endpoint(target_id);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target_id));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, proxy_id));

  // Neither late discovery nor the original deadline may revive an unused route.
  auto proxy = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  info.set_id(proxy_id);
  info.set_name("discovery-proxy");
  info.set_listen(0, "ipv4://127.0.0.1:22004");
  proxy->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  discovery.add_node(proxy);
  connector->on_discovery_event(atapp::etcd_discovery_action_t::kPut, proxy);
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  atapp::test_access::set_sys_now(atapp::app::get_sys_now() + local.get_configure_message_timeout());
  local.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, proxy_id));
  CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
}
#endif

// ============================================================
// E.1: discovery_delete_then_put_reconnect
// The PUT must wake an existing message without another send.
// ============================================================
CASE_TEST(atapp_discovery_reconnect, discovery_delete_then_put_reconnect) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "test_access::handle_info() only available in Debug builds, skip"
                  << '\n';
  return;
#else
  reset_disc_test_context();

  std::string conf1 = get_disc_test_conf_path("atapp_test_discovery_1.yaml");
  std::string conf2 = get_disc_test_conf_path("atapp_test_discovery_2.yaml");
  std::string conf3 = get_disc_test_conf_path("atapp_test_discovery_3.yaml");

  if (check_disc_and_skip_if_missing(conf1)) return;
  if (check_disc_and_skip_if_missing(conf2)) return;
  if (check_disc_and_skip_if_missing(conf3)) return;

  atframework::atapp::app node1;
  atframework::atapp::app node2;
  atframework::atapp::app upstream;

  const char *args3[] = {"upstream", "-c", conf3.c_str(), "start"};
  CASE_EXPECT_EQ(0, upstream.init(nullptr, 4, args3, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args2[] = {"node2", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, node2.init(nullptr, 4, args2, nullptr));

  // Wait for bus connections
  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto b2 = node2.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && b2 && b2->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1_disc, n2_disc, up_disc;
  setup_discovery_test_env(node1, node2, upstream, n1_disc, n2_disc, up_disc);

  // Pump until node1→node2 handle is ready (direct connection, allow_direct_connection=true)
  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(node2.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  // Verify initial state: handle ready, message works
  setup_receive_callback(node2, "E.1");
  CASE_EXPECT_EQ(0, send_test_message(node1, node2.get_app_id(), "before-delete-E1"));
  pump_apps_until([&]() { return g_disc_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8), upstream,
                  node1, node2);
  CASE_EXPECT_EQ(1, g_disc_test_ctx.received_message_count);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);
  if (!n1_conn) return;

  // Verify handle is ready before topology change
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, node2.get_app_id()));

  const auto id = node2.get_app_id();
  const auto before = atapp::test_access::handle_info(n1_conn, id);
  CASE_EXPECT_TRUE(before.exists && !before.dirty);
  CASE_EXPECT_EQ(0, node2.get_bus_node()->disconnect(node1.get_app_id()));
  CASE_EXPECT_EQ(0, node1.get_bus_node()->disconnect(id));
  auto &registry = node1.get_service_discovery_module()->get_global_discovery();
  registry.remove_node(n2_disc);
  n1_conn->on_discovery_event(atapp::etcd_discovery_action_t::kDelete, n2_disc);
  CASE_EXPECT_EQ(0, send_test_message(node1, id, "while-missing"));
  CASE_EXPECT_EQ(1u, node1.get_endpoint(id)->get_pending_message_count());
  const auto waiting = atapp::test_access::handle_info(n1_conn, id);
  CASE_EXPECT_TRUE(waiting.exists && !waiting.dirty && waiting.timer_handle.expired());
  CASE_EXPECT_EQ(before.attempts, waiting.attempts);
  CASE_EXPECT_EQ(0u, waiting.proxy_bus_id);
  registry.add_node(n2_disc);
  n1_conn->on_discovery_event(atapp::etcd_discovery_action_t::kPut, n2_disc);
  const auto changed = atapp::test_access::handle_info(n1_conn, id);
  CASE_EXPECT_TRUE(changed.exists && changed.dirty);
  CASE_EXPECT_EQ(before.attempts, changed.attempts);
  pump_apps_until([&] { return g_disc_test_ctx.received_message_count >= 2; }, std::chrono::seconds(8), upstream, node1,
                  node2);
  CASE_EXPECT_EQ(2, g_disc_test_ctx.received_message_count);
  CASE_EXPECT_TRUE(g_disc_test_ctx.received_messages ==
                   std::vector<std::string>({"before-delete-E1", "while-missing"}));
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, id));
  CASE_EXPECT_EQ(before.attempts + 1, atapp::test_access::handle_info(n1_conn, id).attempts);

  // Verify handle recovered: send message again
  reset_disc_test_context();
  setup_receive_callback(node2, "E.1");
  CASE_EXPECT_EQ(0, send_test_message(node1, node2.get_app_id(), "after-put-E1"));
  pump_apps_until([&]() { return g_disc_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8), upstream,
                  node1, node2);
  CASE_EXPECT_EQ(1, g_disc_test_ctx.received_message_count);
  if (!g_disc_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("after-put-E1", g_disc_test_ctx.received_messages[0]);
  }
#endif
}

// ============================================================
// E.2: existing physical connections survive discovery loss. Idle disconnects do not redial.
CASE_TEST(atapp_discovery_reconnect, discovery_missing_idle_disconnect_cleanup) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_disc_test_context();

  std::string conf1 = get_disc_test_conf_path("atapp_test_discovery_1.yaml");
  std::string conf2 = get_disc_test_conf_path("atapp_test_discovery_2.yaml");
  std::string conf3 = get_disc_test_conf_path("atapp_test_discovery_3.yaml");

  if (check_disc_and_skip_if_missing(conf1)) return;
  if (check_disc_and_skip_if_missing(conf2)) return;
  if (check_disc_and_skip_if_missing(conf3)) return;

  atframework::atapp::app node1;
  atframework::atapp::app node2;
  atframework::atapp::app upstream;

  const char *args3[] = {"upstream", "-c", conf3.c_str(), "start"};
  CASE_EXPECT_EQ(0, upstream.init(nullptr, 4, args3, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args2[] = {"node2", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, node2.init(nullptr, 4, args2, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto b2 = node2.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && b2 && b2->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1_disc, n2_disc, up_disc;
  setup_discovery_test_env(node1, node2, upstream, n1_disc, n2_disc, up_disc);

  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(node2.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);
  if (!n1_conn) return;

  CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, node2.get_app_id()));

  // Remove node2 discovery from node1 so reconnect can't find it
  node1.get_service_discovery_module()->get_global_discovery().remove_node(n2_disc);
  const auto id = node2.get_app_id();
  n1_conn->on_discovery_event(atapp::etcd_discovery_action_t::kDelete, n2_disc);
  setup_receive_callback(node2, "E.2");
  CASE_EXPECT_EQ(0, send_test_message(node1, id, "reuse"));
  pump_apps_until([&] { return g_disc_test_ctx.received_message_count >= 1; }, std::chrono::seconds(8), upstream, node1,
                  node2);
  CASE_EXPECT_EQ(1, g_disc_test_ctx.received_message_count);
  const auto before = atapp::test_access::handle_info(n1_conn, id);
  CASE_EXPECT_EQ(0, node2.get_bus_node()->disconnect(node1.get_app_id()));
  CASE_EXPECT_EQ(0, node1.get_bus_node()->disconnect(id));
  auto restore = gsl::finally([] { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  atapp::test_access::set_sys_now(atapp::app::get_sys_now() + node1.get_configure_message_timeout());
  node1.tick();
  const auto idle = atapp::test_access::handle_info(n1_conn, id);
  CASE_EXPECT_TRUE(idle.exists && idle.timer_handle.expired());
  CASE_EXPECT_EQ(before.attempts, idle.attempts);
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(n1_conn, id));
  atapp::test_access::set_sys_now(node1.get_endpoint(id)->get_gc_timepoint());
  node1.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(n1_conn, id));
#endif
}

// ============================================================
// E.3: reconnect_exponential_backoff
// Config: start_interval=2s, max_interval=8s
// Verify: intervals double 2s→4s→8s then cap at max_interval
// ============================================================
CASE_TEST(atapp_discovery_reconnect, reconnect_exponential_backoff) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_disc_test_context();

  std::string conf1 = get_disc_test_conf_path("atapp_test_discovery_1b.yaml");
  std::string conf2 = get_disc_test_conf_path("atapp_test_discovery_2.yaml");
  std::string conf3 = get_disc_test_conf_path("atapp_test_discovery_3.yaml");

  if (check_disc_and_skip_if_missing(conf1)) return;
  if (check_disc_and_skip_if_missing(conf2)) return;
  if (check_disc_and_skip_if_missing(conf3)) return;

  atframework::atapp::app node1;
  atframework::atapp::app node2;
  atframework::atapp::app upstream;

  const char *args3[] = {"upstream", "-c", conf3.c_str(), "start"};
  CASE_EXPECT_EQ(0, upstream.init(nullptr, 4, args3, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args2[] = {"node2", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, node2.init(nullptr, 4, args2, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto b2 = node2.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && b2 && b2->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1_disc, n2_disc, up_disc;
  setup_discovery_test_env(node1, node2, upstream, n1_disc, n2_disc, up_disc);

  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(node2.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);
  if (!n1_conn) return;

  CASE_EXPECT_TRUE(atapp::test_access::is_ready(n1_conn, node2.get_app_id()));

  auto restore = gsl::finally([] { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const auto id = node2.get_app_id();
  auto before = atapp::test_access::handle_info(n1_conn, id);
  // Reject real TCP handshakes before registration. Every submitted retry must reach the peer exactly once.
  auto local = node1.get_bus_node();
  auto remote = node2.get_bus_node();
  CASE_EXPECT_EQ(0, remote->disconnect(node1.get_app_id()));
  CASE_EXPECT_EQ(0, local->disconnect(id));
  auto original = remote->get_on_new_connection_handle();
  size_t accepts = 0;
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
  auto start = atapp::app::get_sys_now();
  CASE_EXPECT_EQ(0, send_test_message(node1, id, "start"));
  size_t submissions = before.attempts;
  // Keep demand alive past the former retry budget. Late arrivals may not reset the physical deadline.
  for (int seconds : {2, 4, 8, 8, 8, 8, 8, 8, 8, 8}) {
    auto state = atapp::test_access::handle_info(n1_conn, id);
    ++submissions;
    CASE_EXPECT_EQ(submissions, state.attempts);
    const auto delay = std::chrono::seconds(seconds);
    CASE_EXPECT_TRUE(state.reconnect_next_timepoint >= start + delay);
    CASE_EXPECT_TRUE(state.reconnect_next_timepoint <= atapp::app::get_sys_now() + delay);
    if (state.reconnect_next_timepoint <= start) {
      return;
    }
    pump_apps_until([&] { return local->get_connection_timer_size() == 0; }, std::chrono::seconds(8), upstream, node1,
                    node2);
    CASE_EXPECT_EQ(submissions - before.attempts, accepts);
    CASE_EXPECT_FALSE(atapp::test_access::handle_info(n1_conn, id).dialing);
    start = state.reconnect_next_timepoint;
    atapp::test_access::set_sys_now(start - std::chrono::seconds(1));
    node1.tick();
    CASE_EXPECT_EQ(0, send_test_message(node1, id, "renew"));
    CASE_EXPECT_EQ(submissions, atapp::test_access::handle_info(n1_conn, id).attempts);
    atapp::test_access::set_sys_now(start);
    node1.tick();
  }
  CASE_EXPECT_EQ(submissions + 1, atapp::test_access::handle_info(n1_conn, id).attempts);
  pump_apps_until([&] { return local->get_connection_timer_size() == 0; }, std::chrono::seconds(8), upstream, node1,
                  node2);
  CASE_EXPECT_EQ(submissions + 1 - before.attempts, accepts);
  auto endpoint = node1.mutable_endpoint(n2_disc);
  CASE_EXPECT_TRUE(endpoint != nullptr);
  if (!endpoint) {
    return;
  }
  auto final_state = atapp::test_access::handle_info(n1_conn, id);
  atapp::test_access::set_sys_now(endpoint->get_next_pending_message_timeout());
  node1.tick();
  CASE_EXPECT_EQ(0u, endpoint->get_pending_message_count());
  CASE_EXPECT_EQ(submissions + 1, atapp::test_access::handle_info(n1_conn, id).attempts);
  atapp::test_access::set_sys_now((std::max)(endpoint->get_gc_timepoint(), final_state.reconnect_next_timepoint));
  node1.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(n1_conn, id));
#endif
}

// ============================================================
// E.4: reconnect_timer_replaced_by_earlier
// Config: start_interval=30s, lost_topology_timeout=8s
// A near topology timeout replaces the far cooldown cleanup deadline.
// ============================================================
CASE_TEST(atapp_discovery_reconnect, reconnect_timer_replaced_by_earlier) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_disc_test_context();

  // Use discovery_4.yaml: reconnect_start_interval=30s, lost_topology_timeout=8s
  std::string conf1 = get_disc_test_conf_path("atapp_test_discovery_4.yaml");
  std::string conf2 = get_disc_test_conf_path("atapp_test_discovery_2.yaml");
  std::string conf3 = get_disc_test_conf_path("atapp_test_discovery_3.yaml");

  if (check_disc_and_skip_if_missing(conf1)) return;
  if (check_disc_and_skip_if_missing(conf2)) return;
  if (check_disc_and_skip_if_missing(conf3)) return;

  atframework::atapp::app node1;
  atframework::atapp::app node2;
  atframework::atapp::app upstream;

  const char *args3[] = {"upstream", "-c", conf3.c_str(), "start"};
  CASE_EXPECT_EQ(0, upstream.init(nullptr, 4, args3, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args2[] = {"node2", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, node2.init(nullptr, 4, args2, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto b2 = node2.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && b2 && b2->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1_disc, n2_disc, up_disc;
  setup_discovery_test_env(node1, node2, upstream, n1_disc, n2_disc, up_disc);

  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(node2.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);
  if (!n1_conn) return;

  auto epoch = std::chrono::system_clock::from_time_t(0);

  fail_direct_route(node1, node2, n2_disc);
  node1.remove_endpoint(node2.get_app_id());
  // Record the FAR pending_timer_timeout
  auto dbg_far = atapp::test_access::handle_info(n1_conn, node2.get_app_id());
  CASE_EXPECT_TRUE(dbg_far.exists);
  auto far_timeout = dbg_far.pending_timer_timeout;
  CASE_EXPECT_NE(epoch, far_timeout);
  CASE_MSG_INFO() << "E.4: FAR timer set (start_interval=30s), retry_times=" << dbg_far.reconnect_retry_times << '\n';

  // Step 2: DELETE schedules topology cleanup at now+8s.
  // Since 8s < 30s → existing FAR timer is REPLACED by NEAR timer
  atapp::test_access::delete_topology_peer(node1, node2.get_app_id());
  CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_conn, node2.get_app_id()));

  // Record the NEAR pending_timer_timeout
  auto dbg_near = atapp::test_access::handle_info(n1_conn, node2.get_app_id());
  CASE_EXPECT_TRUE(dbg_near.exists);
  auto near_timeout = dbg_near.pending_timer_timeout;
  CASE_EXPECT_NE(epoch, near_timeout);

  // ---- Core assertion: pending_timer_timeout DECREASED ----
  CASE_EXPECT_LT(near_timeout, far_timeout);
  CASE_MSG_INFO() << "E.4: NEAR timer replaced FAR timer ("
                  << std::chrono::duration_cast<std::chrono::seconds>(near_timeout - far_timeout).count()
                  << "s earlier)" << '\n';

  // Verify the near timeout is approximately lost_topology_timeout (8s) from now
  auto now = atframework::atapp::app::get_sys_now();
  auto near_from_now = std::chrono::duration_cast<std::chrono::seconds>(near_timeout - now);
  CASE_EXPECT_GE(near_from_now.count(), 7);  // approximately 8s (±1s jitter)
  CASE_EXPECT_LE(near_from_now.count(), 9);
  CASE_MSG_INFO() << "E.4: near_timeout is +" << near_from_now.count() << "s from now" << '\n';

  // Expiring topology first must not let a replacement endpoint bypass the physical cooldown.
  const auto id = node2.get_app_id();
  atapp::test_access::set_sys_now(near_timeout + std::chrono::seconds(1));
  node1.tick();
  const auto cooled = atapp::test_access::handle_info(n1_conn, id);
  CASE_EXPECT_TRUE(cooled.exists);
  CASE_EXPECT_EQ(far_timeout, cooled.pending_timer_timeout);
  atapp::test_access::put_topology_peer(node1, id, upstream.get_app_id());
  CASE_EXPECT_TRUE(node1.mutable_endpoint(n2_disc) != nullptr);
  CASE_EXPECT_EQ(0, send_test_message(node1, id, "replacement"));
  const auto rebuilt = atapp::test_access::handle_info(n1_conn, id);
  CASE_EXPECT_EQ(dbg_far.attempts, rebuilt.attempts);
  CASE_EXPECT_EQ(far_timeout, rebuilt.reconnect_next_timepoint);
  node1.remove_endpoint(id);
  atapp::test_access::set_sys_now(far_timeout + std::chrono::seconds(1));
  node1.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(n1_conn, id));

  // Restore system time
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
}

// ============================================================
// E.5: reconnect_timer_skip_if_later
// An existing cooldown cleanup deadline is earlier than the new topology timeout.
// ============================================================
CASE_TEST(atapp_discovery_reconnect, reconnect_timer_skip_if_later) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_disc_test_context();

  std::string conf1 = get_disc_test_conf_path("atapp_test_discovery_1.yaml");
  std::string conf2 = get_disc_test_conf_path("atapp_test_discovery_2.yaml");
  std::string conf3 = get_disc_test_conf_path("atapp_test_discovery_3.yaml");

  if (check_disc_and_skip_if_missing(conf1)) return;
  if (check_disc_and_skip_if_missing(conf2)) return;
  if (check_disc_and_skip_if_missing(conf3)) return;

  atframework::atapp::app node1;
  atframework::atapp::app node2;
  atframework::atapp::app upstream;

  const char *args3[] = {"upstream", "-c", conf3.c_str(), "start"};
  CASE_EXPECT_EQ(0, upstream.init(nullptr, 4, args3, nullptr));
  const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
  CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));
  const char *args2[] = {"node2", "-c", conf2.c_str(), "start"};
  CASE_EXPECT_EQ(0, node2.init(nullptr, 4, args2, nullptr));

  pump_apps_until(
      [&]() {
        auto b1 = node1.get_bus_node();
        auto b2 = node2.get_bus_node();
        return b1 && b1->get_upstream_endpoint() != nullptr && b2 && b2->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> n1_disc, n2_disc, up_disc;
  setup_discovery_test_env(node1, node2, upstream, n1_disc, n2_disc, up_disc);

  pump_apps_until(
      [&]() {
        auto *ep = node1.get_endpoint(node2.get_app_id());
        return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
      },
      std::chrono::seconds(8), upstream, node1, node2);

  auto n1_conn = node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_conn != nullptr);
  if (!n1_conn) return;

  fail_direct_route(node1, node2, n2_disc);
  node1.remove_endpoint(node2.get_app_id());

  // Record the near cooldown cleanup timer (now+2s)
  auto dbg1 = atapp::test_access::handle_info(n1_conn, node2.get_app_id());
  CASE_EXPECT_TRUE(dbg1.exists);
  auto original_timeout = dbg1.pending_timer_timeout;
  CASE_EXPECT_TRUE(original_timeout != std::chrono::system_clock::from_time_t(0));
  CASE_EXPECT_FALSE(dbg1.timer_handle.expired());
  CASE_MSG_INFO() << "E.5: near cooldown cleanup timer set, timer_expired=" << dbg1.timer_handle.expired() << '\n';

  // DELETE requests topology cleanup at now+32s.
  // Since existing timer (now+2s) is EARLIER than new timer (now+32s), update_timer SKIPS
  atapp::test_access::delete_topology_peer(node1, node2.get_app_id());
  CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_conn, node2.get_app_id()));

  node1.tick();

  auto dbg2 = atapp::test_access::handle_info(n1_conn, node2.get_app_id());
  CASE_EXPECT_TRUE(dbg2.exists);

  // The timer should remain at the original (earlier) timeout
  if (original_timeout != std::chrono::system_clock::from_time_t(0) &&
      dbg2.pending_timer_timeout != std::chrono::system_clock::from_time_t(0)) {
    CASE_EXPECT_EQ(original_timeout, dbg2.pending_timer_timeout);
    CASE_MSG_INFO() << "E.5: timer unchanged (skip later timeout)" << '\n';
  }

  // Restore system time
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
}
