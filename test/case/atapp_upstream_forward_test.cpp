// Copyright 2026 atframework
// Test A: Upstream forwarding data tests
//
// Topology: node1(0x101) --proxy--> upstream(0x102) <--proxy-- node3(0x103)
// node1 sends messages to node3, forwarded through upstream

#include <atframe/atapp.h>
#include <atframe/connectors/atapp_connector_atbus.h>
#include <atframe/modules/etcd_module.h>
#include <atframe/modules/service_discovery_module.h>
#include <detail/libatbus_error.h>

#include <common/file_system.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <gsl/util>
#include <memory>
#include <string>
#include <vector>

#include "atapp_test_access.h"
#include "frame/test_macros.h"
#include "log/log_formatter.h"

void atapp_unit_test_set_print_log_level(atfw::util::log::log_level level);

namespace {

struct upstream_test_context {
  int received_message_count = 0;
  int forward_response_count = 0;
  int32_t last_forward_response_error = 0;
  std::vector<std::string> received_messages;
  std::vector<atframework::atapp::app_id_t> received_direct_source_ids;
};

static upstream_test_context g_upstream_test_ctx;

static void reset_test_context() {
  g_upstream_test_ctx.received_message_count = 0;
  g_upstream_test_ctx.forward_response_count = 0;
  g_upstream_test_ctx.last_forward_response_error = 0;
  g_upstream_test_ctx.received_messages.clear();
  g_upstream_test_ctx.received_direct_source_ids.clear();
}

static std::string get_test_conf_path(const char *filename) {
  std::string conf_path_base;
  atfw::util::file_system::dirname(__FILE__, 0, conf_path_base);
  return conf_path_base + "/" + filename;
}

static bool check_and_skip_if_missing(const std::string &path) {
  if (!atfw::util::file_system::is_exist(path.c_str())) {
    CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << path << " not found, skip this test" << '\n';
    return true;
  }
  return false;
}

struct three_node_apps {
  atframework::atapp::app node1;
  atframework::atapp::app upstream;
  atframework::atapp::app node3;

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> node1_discovery;
  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> upstream_discovery;
  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> node3_discovery;

  bool init_all() {
    std::string conf1 = get_test_conf_path("atapp_test_upstream_1.yaml");
    std::string conf2 = get_test_conf_path("atapp_test_upstream_2.yaml");
    std::string conf3 = get_test_conf_path("atapp_test_upstream_3.yaml");

    if (check_and_skip_if_missing(conf1)) return false;
    if (check_and_skip_if_missing(conf2)) return false;
    if (check_and_skip_if_missing(conf3)) return false;

    // Init upstream first (it needs to be listening before children connect)
    const char *args_up[] = {"upstream", "-c", conf2.c_str(), "start"};
    if (upstream.init(nullptr, 4, args_up, nullptr) != 0) {
      CASE_MSG_INFO() << CASE_MSG_FCOLOR(RED) << "Failed to init upstream app" << '\n';
      return false;
    }

    const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
    if (node1.init(nullptr, 4, args1, nullptr) != 0) {
      CASE_MSG_INFO() << CASE_MSG_FCOLOR(RED) << "Failed to init node1 app" << '\n';
      return false;
    }

    const char *args3[] = {"node3", "-c", conf3.c_str(), "start"};
    if (node3.init(nullptr, 4, args3, nullptr) != 0) {
      CASE_MSG_INFO() << CASE_MSG_FCOLOR(RED) << "Failed to init node3 app" << '\n';
      return false;
    }

    return true;
  }

  void pump_until(const std::function<bool()> &cond, std::chrono::seconds timeout = std::chrono::seconds(8)) {
    auto start = atfw::util::time::time_utility::sys_now();
    auto end = start + timeout;
    while (!cond() && atfw::util::time::time_utility::sys_now() < end) {
      upstream.run_noblock();
      node1.run_noblock();
      node3.run_noblock();
      CASE_THREAD_SLEEP_MS(1);
      atfw::util::time::time_utility::update();
    }
  }

  void pump_until_connected(std::chrono::seconds timeout = std::chrono::seconds(8)) {
    pump_until(
        [this]() {
          auto *ep_on_node1 = node1.get_endpoint(node3.get_app_id());
          auto *ep_on_node3 = node3.get_endpoint(node1.get_app_id());
          return ep_on_node1 != nullptr && ep_on_node1->get_ready_connection_handle() != nullptr &&
                 ep_on_node3 != nullptr && ep_on_node3->get_ready_connection_handle() != nullptr;
        },
        timeout);
  }

  void inject_all_discovery() {
    node1_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    upstream_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    node3_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();

    {
      atapp::protocol::atapp_discovery info;
      node1.pack(info);
      node1_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }
    {
      atapp::protocol::atapp_discovery info;
      upstream.pack(info);
      upstream_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }
    {
      atapp::protocol::atapp_discovery info;
      node3.pack(info);
      node3_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }

    // All nodes know about all other nodes
    auto &node1_gd = node1.get_service_discovery_module()->get_global_discovery();
    auto &upstream_gd = upstream.get_service_discovery_module()->get_global_discovery();
    auto &node3_gd = node3.get_service_discovery_module()->get_global_discovery();

    node1_gd.add_node(node1_discovery);
    node1_gd.add_node(upstream_discovery);
    node1_gd.add_node(node3_discovery);

    upstream_gd.add_node(node1_discovery);
    upstream_gd.add_node(upstream_discovery);
    upstream_gd.add_node(node3_discovery);

    node3_gd.add_node(node1_discovery);
    node3_gd.add_node(upstream_discovery);
    node3_gd.add_node(node3_discovery);
  }

  void inject_discovery_without_node3() {
    node1_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    upstream_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();

    {
      atapp::protocol::atapp_discovery info;
      node1.pack(info);
      node1_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }
    {
      atapp::protocol::atapp_discovery info;
      upstream.pack(info);
      upstream_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }

    auto &node1_gd = node1.get_service_discovery_module()->get_global_discovery();
    auto &upstream_gd = upstream.get_service_discovery_module()->get_global_discovery();
    auto &node3_gd = node3.get_service_discovery_module()->get_global_discovery();

    node1_gd.add_node(node1_discovery);
    node1_gd.add_node(upstream_discovery);

    upstream_gd.add_node(node1_discovery);
    upstream_gd.add_node(upstream_discovery);

    node3_gd.add_node(upstream_discovery);
  }

  void inject_node3_discovery_later() {
    node3_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    {
      atapp::protocol::atapp_discovery info;
      node3.pack(info);
      node3_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }

    auto &node1_gd = node1.get_service_discovery_module()->get_global_discovery();
    auto &upstream_gd = upstream.get_service_discovery_module()->get_global_discovery();
    auto &node3_gd = node3.get_service_discovery_module()->get_global_discovery();

    node1_gd.add_node(node3_discovery);
    upstream_gd.add_node(node3_discovery);
    node3_gd.add_node(node1_discovery);
    node3_gd.add_node(node3_discovery);
  }

  void setup_topology() {
    // Update bus node topology registries (required for mutable_connection_handle to find peers)
    auto bus1 = node1.get_bus_node();
    auto bus_up = upstream.get_bus_node();
    auto bus3 = node3.get_bus_node();

    if (bus_up && bus_up->get_topology_registry()) {
      bus_up->get_topology_registry()->update_peer(node1.get_app_id(), upstream.get_app_id(), nullptr);
      bus_up->get_topology_registry()->update_peer(node3.get_app_id(), upstream.get_app_id(), nullptr);
    }
    if (bus1 && bus1->get_topology_registry()) {
      bus1->get_topology_registry()->update_peer(upstream.get_app_id(), 0, nullptr);
      bus1->get_topology_registry()->update_peer(node3.get_app_id(), upstream.get_app_id(), nullptr);
    }
    if (bus3 && bus3->get_topology_registry()) {
      bus3->get_topology_registry()->update_peer(upstream.get_app_id(), 0, nullptr);
      bus3->get_topology_registry()->update_peer(node1.get_app_id(), upstream.get_app_id(), nullptr);
    }

    // Also update connector-level topology (for handle-level routing)
    auto up_connector = upstream.get_atbus_connector();
    if (up_connector) {
      up_connector->update_topology_peer(node1.get_app_id(), upstream.get_app_id(), nullptr);
      up_connector->update_topology_peer(node3.get_app_id(), upstream.get_app_id(), nullptr);
    }

    auto n1_connector = node1.get_atbus_connector();
    if (n1_connector) {
      n1_connector->update_topology_peer(upstream.get_app_id(), 0, nullptr);
      n1_connector->update_topology_peer(node3.get_app_id(), upstream.get_app_id(), nullptr);
    }

    auto n3_connector = node3.get_atbus_connector();
    if (n3_connector) {
      n3_connector->update_topology_peer(upstream.get_app_id(), 0, nullptr);
      n3_connector->update_topology_peer(node1.get_app_id(), upstream.get_app_id(), nullptr);
    }
  }

  void create_endpoints() {
    CASE_EXPECT_TRUE(node1.mutable_endpoint(node3_discovery));
    CASE_EXPECT_TRUE(node1.mutable_endpoint(upstream_discovery));
    CASE_EXPECT_TRUE(upstream.mutable_endpoint(node1_discovery));
    CASE_EXPECT_TRUE(upstream.mutable_endpoint(node3_discovery));
    CASE_EXPECT_TRUE(node3.mutable_endpoint(node1_discovery));
    CASE_EXPECT_TRUE(node3.mutable_endpoint(upstream_discovery));
  }
};

static void check_proxy_becomes_active(bool already_ready) {
  using app_type = atframework::atapp::app;
  int upstream_received = 0;
  int target_received = 0;
  three_node_apps apps;
  const bool initialized = apps.init_all();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;

  const auto upstream_id = apps.upstream.get_app_id();
  const auto target_id = apps.node3.get_app_id();
  auto connected = [&]() {
    auto bus1 = apps.node1.get_bus_node();
    auto bus3 = apps.node3.get_bus_node();
    return bus1 && bus3 && bus1->is_endpoint_available(upstream_id) && bus3->is_endpoint_available(upstream_id);
  };
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  apps.inject_all_discovery();
  apps.setup_topology();

  // Create the upstream's proxy record before it has an application endpoint of its own.
  auto target = apps.node1.mutable_endpoint(apps.node3_discovery);
  CASE_EXPECT_TRUE(target != nullptr);
  if (!target) return;
  CASE_EXPECT_TRUE(apps.node1.get_endpoint(upstream_id) == nullptr);
#if !defined(NDEBUG)
  constexpr uint32_t kAtbusHandleFlagActiveConnection = 0x01;  // atbus_connection_handle_flags_t::kActiveConnection
  auto connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(connector != nullptr);
  if (!connector) return;
  CASE_EXPECT_EQ(upstream_id, atapp::test_access::proxy_bus_id(connector, target_id));
  auto before = atapp::test_access::handle_info(connector, upstream_id);
  CASE_EXPECT_EQ(1u, before.proxy_for_count);
  CASE_EXPECT_EQ(0u, before.flags & kAtbusHandleFlagActiveConnection);
  // A late proxy picks up the existing connection. Exercise promotion on both sides of a ready event.
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, upstream_id));
  atapp::test_access::set_unready(connector, upstream_id);
  if (already_ready) {
    // Simulate the transport reporting readiness before the application binds its handle.
    atapp::test_access::set_ready(connector, upstream_id);
  }
  CASE_EXPECT_EQ(already_ready, atapp::test_access::is_ready(connector, upstream_id));
#else
  (void)already_ready;
#endif

  auto upstream = apps.node1.mutable_endpoint(apps.upstream_discovery);
  CASE_EXPECT_TRUE(upstream != nullptr);
  if (!upstream) return;
  auto *handle = upstream->get_ready_connection_handle();
  CASE_EXPECT_TRUE(handle != nullptr);
  if (handle != nullptr) {
    CASE_EXPECT_EQ(upstream_id, handle->get_private_data_u64());
  }
#if !defined(NDEBUG)
  auto after = atapp::test_access::handle_info(connector, upstream_id);
  CASE_EXPECT_NE(0u, after.flags & kAtbusHandleFlagActiveConnection);
  CASE_EXPECT_EQ(1u, after.proxy_for_count);
  CASE_EXPECT_EQ(0u, after.reconnect_retry_times);
  CASE_EXPECT_TRUE(after.timer_handle.expired());
#endif

  auto receive = [&, upstream_id](app_type &receiver, const app_type::message_sender_t &sender,
                                  const app_type::message_t &msg) {
    std::string payload{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    if (&receiver == &apps.upstream) {
      ++upstream_received;
      CASE_EXPECT_EQ(apps.node1.get_app_id(), sender.direct_source_id);
      CASE_EXPECT_EQ("to-upstream", payload);
    } else {
      ++target_received;
      CASE_EXPECT_EQ(upstream_id, sender.direct_source_id);
      CASE_EXPECT_EQ("to-target", payload);
    }
    return 0;
  };
  apps.upstream.set_evt_on_forward_request(receive);
  apps.node3.set_evt_on_forward_request(receive);
  auto send = [&apps](uint64_t id, const char *payload) {
    return apps.node1.send_message(
        id, 100, gsl::span<const unsigned char>{reinterpret_cast<const unsigned char *>(payload), strlen(payload)});
  };
  CASE_EXPECT_EQ(0, send(upstream_id, "to-upstream"));
  CASE_EXPECT_EQ(0, send(target_id, "to-target"));
  apps.pump_until([&]() { return upstream_received > 0 && target_received > 0; });
  CASE_EXPECT_EQ(1, upstream_received);
  CASE_EXPECT_EQ(1, target_received);

  apps.node1.remove_endpoint(target_id);
  CASE_EXPECT_TRUE(upstream->get_ready_connection_handle() != nullptr);
#if !defined(NDEBUG)
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target_id));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, upstream_id).proxy_for_count);
#endif
  apps.node1.remove_endpoint(upstream_id);
  CASE_EXPECT_FALSE(upstream->has_connection_handle());
#if !defined(NDEBUG)
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, upstream_id));
#endif
}

}  // namespace

// ============================================================
// A.1: upstream_wait_discovery_then_send
// node3 discovery is delayed. After it arrives, node1 creates the endpoint,
// sends a message, and verifies immediate delivery via the upstream proxy.
// ============================================================
CASE_TEST(atapp_upstream_forward, upstream_wait_discovery_then_send) {
  reset_test_context();

  three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  // Wait for all upstream connections to be established
  apps.pump_until(
      [&apps]() {
        auto bus1 = apps.node1.get_bus_node();
        auto bus3 = apps.node3.get_bus_node();
        return bus1 && bus1->get_upstream_endpoint() != nullptr && bus3 && bus3->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8));

  // Phase 1: Only inject discovery for node1 and upstream, NOT node3 yet
  apps.inject_discovery_without_node3();

  // Setup topology and endpoints for upstream connections only
  auto bus1 = apps.node1.get_bus_node();
  auto bus_up = apps.upstream.get_bus_node();
  auto bus3 = apps.node3.get_bus_node();

  if (bus_up && bus_up->get_topology_registry()) {
    bus_up->get_topology_registry()->update_peer(apps.node1.get_app_id(), apps.upstream.get_app_id(), nullptr);
  }
  if (bus1 && bus1->get_topology_registry()) {
    bus1->get_topology_registry()->update_peer(apps.upstream.get_app_id(), 0, nullptr);
  }
  if (bus3 && bus3->get_topology_registry()) {
    bus3->get_topology_registry()->update_peer(apps.upstream.get_app_id(), 0, nullptr);
  }

  auto up_connector = apps.upstream.get_atbus_connector();
  if (up_connector) {
    up_connector->update_topology_peer(apps.node1.get_app_id(), apps.upstream.get_app_id(), nullptr);
  }
  auto n1_connector = apps.node1.get_atbus_connector();
  if (n1_connector) {
    n1_connector->update_topology_peer(apps.upstream.get_app_id(), 0, nullptr);
  }
  auto n3_connector = apps.node3.get_atbus_connector();
  if (n3_connector) {
    n3_connector->update_topology_peer(apps.upstream.get_app_id(), 0, nullptr);
  }

  CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(apps.upstream_discovery));
  CASE_EXPECT_TRUE(apps.upstream.mutable_endpoint(apps.node1_discovery));

  // Verify no endpoint for node3 yet on node1
  CASE_EXPECT_TRUE(apps.node1.get_endpoint(apps.node3.get_app_id()) == nullptr);

  // Set up message callback on node3
  apps.node3.set_evt_on_forward_request([](atframework::atapp::app &, const atframework::atapp::app::message_sender_t &,
                                           const atframework::atapp::app::message_t &msg) {
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_upstream_test_ctx.received_messages.emplace_back(received.data(), received.size());
    ++g_upstream_test_ctx.received_message_count;
    CASE_MSG_INFO() << "A.1: node3 received message: " << received << '\n';
    return 0;
  });

  // Phase 2: Node3 discovery arrives — inject and set up topology
  apps.inject_node3_discovery_later();

  if (bus_up && bus_up->get_topology_registry()) {
    bus_up->get_topology_registry()->update_peer(apps.node3.get_app_id(), apps.upstream.get_app_id(), nullptr);
  }
  if (bus1 && bus1->get_topology_registry()) {
    bus1->get_topology_registry()->update_peer(apps.node3.get_app_id(), apps.upstream.get_app_id(), nullptr);
  }
  if (bus3 && bus3->get_topology_registry()) {
    bus3->get_topology_registry()->update_peer(apps.node1.get_app_id(), apps.upstream.get_app_id(), nullptr);
  }
  if (n1_connector) {
    n1_connector->update_topology_peer(apps.node3.get_app_id(), apps.upstream.get_app_id(), nullptr);
  }
  if (up_connector) {
    up_connector->update_topology_peer(apps.node3.get_app_id(), apps.upstream.get_app_id(), nullptr);
  }
  if (n3_connector) {
    n3_connector->update_topology_peer(apps.node1.get_app_id(), apps.upstream.get_app_id(), nullptr);
  }

  // Create endpoints for node3 on all nodes
  CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(apps.node3_discovery));
  CASE_EXPECT_TRUE(apps.upstream.mutable_endpoint(apps.node3_discovery));
  CASE_EXPECT_TRUE(apps.node3.mutable_endpoint(apps.node1_discovery));
  CASE_EXPECT_TRUE(apps.node3.mutable_endpoint(apps.upstream_discovery));

  // Verify node3 endpoint now exists on node1 and handle is ready (proxied via upstream)
  auto *ep_node3 = apps.node1.get_endpoint(apps.node3.get_app_id());
  CASE_EXPECT_TRUE(ep_node3 != nullptr);
  if (ep_node3 != nullptr) {
    CASE_EXPECT_TRUE(ep_node3->get_ready_connection_handle() != nullptr);
    CASE_MSG_INFO() << "A.1: node3 handle ready=" << (ep_node3->get_ready_connection_handle() != nullptr) << '\n';
  }

  // Send message to node3 — should be delivered immediately via proxy
  char msg_data[] = "hello-from-node1-A1";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 0;
  int old_received_message_count = g_upstream_test_ctx.received_message_count;
  int32_t send_ret = apps.node1.send_message(apps.node3.get_app_id(), 100, msg_span, &seq);
  CASE_MSG_INFO() << "A.1: send_message ret=" << send_ret << " seq=" << seq << '\n';
  CASE_EXPECT_EQ(send_ret, 0);

  // Pump until message is delivered
  apps.pump_until([&]() { return g_upstream_test_ctx.received_message_count >= old_received_message_count + 1; });

  CASE_EXPECT_EQ(g_upstream_test_ctx.received_message_count, old_received_message_count + 1);
  if (!g_upstream_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ(g_upstream_test_ctx.received_messages[0], "hello-from-node1-A1");
  }
  CASE_MSG_INFO() << "A.1: Total messages received by node3: " << g_upstream_test_ctx.received_message_count << '\n';
}

// ============================================================
// A.2: upstream_connected_forward_success
// All nodes connected and discovery ready, direct forward should succeed.
// ============================================================
CASE_TEST(atapp_upstream_forward, upstream_connected_forward_success) {
  reset_test_context();

  three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  // Wait for upstream connections
  apps.pump_until(
      [&apps]() {
        auto bus1 = apps.node1.get_bus_node();
        auto bus3 = apps.node3.get_bus_node();
        return bus1 && bus1->get_upstream_endpoint() != nullptr && bus3 && bus3->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8));

  // Inject all discovery and setup topology
  apps.inject_all_discovery();
  apps.setup_topology();
  apps.create_endpoints();

  // Wait until all handles are ready
  apps.pump_until_connected();

  // Set up receive callback on node3
  apps.node3.set_evt_on_forward_request([&apps](atframework::atapp::app &,
                                                const atframework::atapp::app::message_sender_t &sender,
                                                const atframework::atapp::app::message_t &msg) {
    CASE_EXPECT_EQ(apps.node1.get_app_id(), sender.id);
    CASE_EXPECT_EQ(100, msg.type);

    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_upstream_test_ctx.received_messages.emplace_back(received.data(), received.size());
    ++g_upstream_test_ctx.received_message_count;
    CASE_MSG_INFO() << "A.2: node3 received: " << received << '\n';
    return 0;
  });

  // Send from node1 to node3
  char msg_data[] = "upstream-forward-A2";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 200;
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node3.get_app_id(), 100, msg_span, &seq));

  apps.pump_until([&]() { return g_upstream_test_ctx.received_message_count >= 1; });

  CASE_EXPECT_EQ(1, g_upstream_test_ctx.received_message_count);
  if (!g_upstream_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("upstream-forward-A2", g_upstream_test_ctx.received_messages[0]);
  }

  // Also send by name
  char msg_data2[] = "upstream-forward-A2-by-name";
  gsl::span<const unsigned char> msg_span2{reinterpret_cast<const unsigned char *>(msg_data2),
                                           static_cast<size_t>(strlen(msg_data2))};
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node3.get_app_name(), 100, msg_span2, &seq));

  apps.pump_until([&]() { return g_upstream_test_ctx.received_message_count >= 2; });

  CASE_EXPECT_EQ(2, g_upstream_test_ctx.received_message_count);

  // Also send from node3 to node1 (reverse direction)
  int node1_received = 0;
  apps.node1.set_evt_on_forward_request(
      [&node1_received, &apps](atframework::atapp::app &, const atframework::atapp::app::message_sender_t &sender,
                               const atframework::atapp::app::message_t &) {
        CASE_EXPECT_EQ(apps.node3.get_app_id(), sender.id);
        ++node1_received;
        return 0;
      });

  char msg_data3[] = "reverse-A2";
  gsl::span<const unsigned char> msg_span3{reinterpret_cast<const unsigned char *>(msg_data3),
                                           static_cast<size_t>(strlen(msg_data3))};
  CASE_EXPECT_EQ(0, apps.node3.send_message(apps.node1.get_app_id(), 101, msg_span3, &seq));

  apps.pump_until([&]() { return node1_received >= 1; });

  CASE_EXPECT_EQ(1, node1_received);
}

CASE_TEST(atapp_upstream_forward, proxy_becomes_active) { check_proxy_becomes_active(false); }

CASE_TEST(atapp_upstream_forward, send_after_proxy_handle_removed) {
  int received = 0;
  three_node_apps apps;
  const bool initialized = apps.init_all();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;

  const auto proxy_id = apps.upstream.get_app_id();
  const auto target_id = apps.node3.get_app_id();
  auto connected = [&]() {
    return apps.node1.get_bus_node()->is_endpoint_available(proxy_id) &&
           apps.node3.get_bus_node()->is_endpoint_available(proxy_id);
  };
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  apps.inject_all_discovery();
  apps.setup_topology();
  auto target = apps.node1.mutable_endpoint(apps.node3_discovery);
  CASE_EXPECT_TRUE(target && target->get_ready_connection_handle() != nullptr);
  if (!target) return;

  apps.node3.set_evt_on_forward_request(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg) {
        CASE_EXPECT_EQ(proxy_id, sender.direct_source_id);
        CASE_EXPECT_EQ(100 + received, msg.type);
        ++received;
        return 0;
      });

  // Removing the proxy endpoint keeps the route until the target closes its own handle.
  const unsigned char payload[] = "after-removal";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  auto check_send = [&](const auto &destination, int index) {
    CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(apps.upstream_discovery));
    auto *ready = target->get_ready_connection_handle();
    CASE_EXPECT_TRUE(ready != nullptr);
    apps.node1.remove_endpoint(proxy_id);
    CASE_EXPECT_TRUE(apps.node1.get_endpoint(proxy_id) == nullptr);
    CASE_EXPECT_TRUE(apps.node1.get_endpoint(target_id) == target.get());
    CASE_EXPECT_EQ(ready, target->get_ready_connection_handle());
    if (ready == nullptr || ready != target->get_ready_connection_handle()) return;
    ready->close();
    CASE_EXPECT_FALSE(target->has_connection_handle());
    CASE_EXPECT_EQ(0, apps.node1.send_message(destination, 100 + index, data));
    CASE_EXPECT_TRUE(apps.node1.get_endpoint(target_id) == target.get());
    CASE_EXPECT_TRUE(target->get_ready_connection_handle() != nullptr);
    CASE_EXPECT_EQ(0u, target->get_pending_message_count());
  };
  check_send(target_id, 0);
  check_send(apps.node3.get_app_name(), 1);
  check_send(apps.node3_discovery, 2);
  apps.pump_until([&]() { return received == 3; });
  CASE_EXPECT_EQ(3, received);
}

#if !defined(NDEBUG)
CASE_TEST(atapp_upstream_forward, ready_proxy_becomes_active) { check_proxy_becomes_active(true); }

static atapp::test_access::connection_handle_debug_info exhaust_pending_retries(atapp::app &app, atbus::bus_id_t id) {
  const auto &connector = app.get_atbus_connector();
  const auto limit = app.get_origin_configure().bus().reconnect_max_try_times();
  auto state = atapp::test_access::handle_info(connector, id);
  for (uint32_t i = 0; i < limit; ++i) {
    CASE_EXPECT_TRUE(state.exists && !state.timer_handle.expired());
    if (!state.exists || state.timer_handle.expired()) return state;
    CASE_EXPECT_EQ(i + 1, state.reconnect_retry_times);
    atapp::test_access::set_sys_now(state.reconnect_next_timepoint);
    app.tick();
    state = atapp::test_access::handle_info(connector, id);
  }
  CASE_EXPECT_TRUE(state.exists && state.timer_handle.expired());
  CASE_EXPECT_EQ(limit, state.reconnect_retry_times);
  return state;
}

static void check_pending_after_upstream_reconnect(bool exhaust_retries, bool remove_proxy_endpoint = false) {
  int received = 0;
  int failures = 0;
  three_node_apps apps;
  const bool initialized = apps.init_all();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;

  const auto proxy_id = apps.upstream.get_app_id();
  const auto target_id = apps.node3.get_app_id();
  auto local = apps.node1.get_bus_node();
  auto remote = apps.upstream.get_bus_node();
  auto connected = [&]() {
    return local->is_endpoint_available(proxy_id) && remote->is_endpoint_available(apps.node1.get_app_id()) &&
           apps.node3.get_bus_node()->is_endpoint_available(proxy_id);
  };
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  apps.inject_all_discovery();
  apps.setup_topology();
  if (exhaust_retries) {
    // Only the target has an application endpoint. The upstream is a passive proxy.
    CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(apps.node3_discovery) != nullptr);
  } else {
    apps.create_endpoints();
    apps.pump_until_connected();
  }

  auto connector = apps.node1.get_atbus_connector();
  auto *target = apps.node1.get_endpoint(target_id);
  CASE_EXPECT_TRUE(connector != nullptr && target != nullptr);
  if (!connector || !target) return;
  if (!exhaust_retries) {
    CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, proxy_id));
  }
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, target_id));
  CASE_EXPECT_EQ(proxy_id, atapp::test_access::proxy_bus_id(connector, target_id));

  auto restore = gsl::finally([&]() {
    apps.node1.set_evt_on_forward_response(nullptr);
    apps.node3.set_evt_on_forward_request(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  apps.node1.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &, const atapp::app::message_t &, int32_t err) {
        if (err < 0) ++failures;
        return 0;
      });
  apps.node3.set_evt_on_forward_request(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg) {
        ++received;
        CASE_EXPECT_EQ(proxy_id, sender.direct_source_id);
        CASE_EXPECT_EQ("during-outage", std::string(reinterpret_cast<const char *>(msg.data.data()), msg.data.size()));
        return 0;
      });

  // Disconnect both ends without pumping. Keep the topology and discovery records unchanged.
  apps.node1.tick();
  CASE_EXPECT_EQ(0, remote->disconnect(apps.node1.get_app_id()));
  CASE_EXPECT_EQ(0, local->disconnect(proxy_id));
  const unsigned char payload[] = "during-outage";
  CASE_EXPECT_EQ(0,
                 apps.node1.send_message(target_id, 100, gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
  CASE_EXPECT_EQ(1u, target->get_pending_message_count());
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, target_id));
  CASE_EXPECT_EQ(proxy_id, atapp::test_access::proxy_bus_id(connector, target_id));

  const auto deadline = target->get_next_pending_message_timeout();
  if (remove_proxy_endpoint) {
    CASE_EXPECT_TRUE(apps.node1.get_endpoint(proxy_id) != nullptr);
    apps.node1.remove_endpoint(proxy_id);
    CASE_EXPECT_TRUE(apps.node1.get_endpoint(proxy_id) == nullptr);
    CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, proxy_id).proxy_for_count);
    CASE_EXPECT_EQ(proxy_id, atapp::test_access::proxy_bus_id(connector, target_id));
    CASE_EXPECT_TRUE(target->has_connection_handle());
    CASE_EXPECT_EQ(1u, target->get_pending_message_count());
  }
  if (exhaust_retries) {
    const auto stopped = exhaust_pending_retries(apps.node1, proxy_id);
    CASE_EXPECT_EQ(1u, stopped.proxy_for_count);
    CASE_EXPECT_EQ(proxy_id, atapp::test_access::proxy_bus_id(connector, target_id));
    CASE_EXPECT_TRUE(target->has_connection_handle());
    CASE_EXPECT_TRUE(target->get_ready_connection_handle() == nullptr);
    CASE_EXPECT_EQ(1u, target->get_pending_message_count());
    CASE_EXPECT_EQ(0u, local->get_connection_timer_size());
  }

  CASE_EXPECT_EQ(0, local->connect(apps.node1.get_origin_configure().bus().proxy()));
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  CASE_EXPECT_TRUE(atapp::app::get_sys_now() < deadline);
  // No second send is allowed to initiate a new dial.
  CASE_EXPECT_TRUE(target->get_ready_connection_handle() != nullptr);
  if (target->get_ready_connection_handle() == nullptr) return;
  apps.pump_until([&]() { return received > 0; });
  CASE_EXPECT_TRUE(connected());
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, target_id));
  CASE_EXPECT_EQ(proxy_id, atapp::test_access::proxy_bus_id(connector, target_id));
  CASE_EXPECT_EQ(0u, target->get_pending_message_count());
  CASE_EXPECT_EQ(1, received);
  CASE_EXPECT_EQ(0u, atapp::test_access::retry_times(connector, proxy_id));
  atapp::test_access::set_sys_now(deadline);
  apps.node1.tick();
  CASE_EXPECT_EQ(0, failures);
}

CASE_TEST(atapp_upstream_forward, pending_message_after_same_upstream_reconnect) {
  check_pending_after_upstream_reconnect(false);
}

CASE_TEST(atapp_upstream_forward, pending_message_survives_proxy_endpoint_removal) {
  check_pending_after_upstream_reconnect(false, true);
}

CASE_TEST(atapp_upstream_forward, pending_message_after_upstream_retry_exhaustion) {
  check_pending_after_upstream_reconnect(true);
}

static void check_exhausted_upstream_cleanup(bool cancel_proxy) {
  three_node_apps apps;
  const bool initialized = apps.init_all();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto local = apps.node1.get_bus_node();
  auto remote = apps.upstream.get_bus_node();
  const auto proxy_id = apps.upstream.get_app_id();
  const auto target_id = apps.node3.get_app_id();
  auto connected = [&]() {
    return local->is_endpoint_available(proxy_id) && remote->is_endpoint_available(apps.node1.get_app_id());
  };
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  apps.inject_all_discovery();
  apps.setup_topology();
  auto target = apps.node1.mutable_endpoint(apps.node3_discovery);
  auto proxy = apps.node1.mutable_endpoint(apps.upstream_discovery);
  auto connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(target && proxy && connector);
  if (!target || !proxy || !connector) return;
  CASE_EXPECT_TRUE(target->get_ready_connection_handle() != nullptr);
  CASE_EXPECT_TRUE(proxy->get_ready_connection_handle() != nullptr);

  std::vector<int32_t> errors;
  auto restore = gsl::finally([&]() {
    apps.node1.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  apps.node1.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg, int32_t err) {
        errors.push_back(err);
        CASE_EXPECT_EQ(msg.type == 101 ? target_id : proxy_id, sender.id);
        return 0;
      });
  apps.node1.tick();
  CASE_EXPECT_EQ(0, remote->disconnect(apps.node1.get_app_id()));
  CASE_EXPECT_EQ(0, local->disconnect(proxy_id));
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, proxy_id));
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(connector, target_id));
  const unsigned char data[] = "outage";
  const gsl::span<const unsigned char> payload{data, sizeof(data) - 1};
  CASE_EXPECT_EQ(0, apps.node1.send_message(target_id, 101, payload));
  CASE_EXPECT_EQ(0, apps.node1.send_message(proxy_id, 102, payload));
  const auto stopped = exhaust_pending_retries(apps.node1, proxy_id);
  CASE_EXPECT_EQ(1u, stopped.proxy_for_count);
  CASE_EXPECT_TRUE(proxy->has_connection_handle());
  CASE_EXPECT_TRUE(target->has_connection_handle());
  CASE_EXPECT_EQ(proxy_id, atapp::test_access::proxy_bus_id(connector, target_id));
  CASE_EXPECT_TRUE(errors.empty());
  auto &cancelled = cancel_proxy ? proxy : target;
  auto &waiting = cancel_proxy ? target : proxy;
  atapp::atapp_endpoint::weak_ptr_t old_endpoint = cancelled;
  cancelled.reset();
  apps.node1.remove_endpoint(cancel_proxy ? proxy_id : target_id);
  CASE_EXPECT_TRUE(old_endpoint.expired());
  CASE_EXPECT_EQ(cancel_proxy, atapp::test_access::has_handle(connector, target_id));
  CASE_EXPECT_TRUE(waiting->has_connection_handle());
  CASE_EXPECT_EQ(cancel_proxy ? 1u : 0u, atapp::test_access::handle_info(connector, proxy_id).proxy_for_count);
  CASE_EXPECT_TRUE(errors == std::vector<int32_t>({EN_ATBUS_ERR_CLOSING}));

  const auto deadline = waiting->get_next_pending_message_timeout();
  CASE_EXPECT_TRUE(deadline > atapp::app::get_sys_now());
  if (deadline <= atapp::app::get_sys_now()) return;
  atapp::test_access::set_sys_now(deadline);
  apps.node1.tick();
  CASE_EXPECT_EQ(0u, waiting->get_pending_message_count());
  CASE_EXPECT_FALSE(waiting->has_connection_handle());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target_id));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, proxy_id));
  CASE_EXPECT_TRUE(errors == std::vector<int32_t>({EN_ATBUS_ERR_CLOSING, EN_ATBUS_ERR_NODE_TIMEOUT}));
  CASE_EXPECT_EQ(0, local->connect(apps.node1.get_origin_configure().bus().proxy()));
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target_id));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, proxy_id));
  CASE_EXPECT_EQ(2u, errors.size());
  const auto gc = waiting->get_gc_timepoint();
  atapp::atapp_endpoint::weak_ptr_t expired_endpoint = waiting;
  waiting.reset();
  atapp::test_access::set_sys_now(gc);
  apps.node1.tick();
  CASE_EXPECT_TRUE(expired_endpoint.expired());
}

CASE_TEST(atapp_upstream_forward, exhausted_upstream_releases_cancelled_and_expired_queues) {
  check_exhausted_upstream_cleanup(false);
}

CASE_TEST(atapp_upstream_forward, exhausted_proxy_keeps_downstream_after_local_queue_cancelled) {
  check_exhausted_upstream_cleanup(true);
}
#endif

// ============================================================
// A.3: upstream_connected_target_unreachable
// Upstream is connected but target node does not exist.
// ============================================================
CASE_TEST(atapp_upstream_forward, upstream_connected_target_unreachable) {
  reset_test_context();

  three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.pump_until(
      [&apps]() {
        auto bus1 = apps.node1.get_bus_node();
        return bus1 && bus1->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8));

  apps.inject_all_discovery();
  apps.setup_topology();
  apps.create_endpoints();

  apps.pump_until_connected();

  // Send message to a non-existent node ID
  char msg_data[] = "to-nobody-A3";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 300;
  uint64_t nonexistent_id = 0x00000199;

  // Need to create a discovery for the fake node
  auto fake_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  atapp::protocol::atapp_discovery fake_info;
  fake_info.set_id(nonexistent_id);
  fake_info.set_name("nonexistent-node");
  fake_discovery->copy_from(fake_info, atapp::etcd_discovery_node::node_version(), 0);
  apps.node1.get_service_discovery_module()->get_global_discovery().add_node(fake_discovery);
  apps.node1.mutable_endpoint(fake_discovery);

  // Setup forward response to capture error
  apps.node1.set_evt_on_forward_response([](atframework::atapp::app &,
                                            const atframework::atapp::app::message_sender_t &,
                                            const atframework::atapp::app::message_t &, int32_t error_code) {
    g_upstream_test_ctx.last_forward_response_error = error_code;
    ++g_upstream_test_ctx.forward_response_count;
    CASE_MSG_INFO() << "A.3: forward response error_code=" << error_code << '\n';
    return 0;
  });

  int32_t ret = apps.node1.send_message(nonexistent_id, 100, msg_span, &seq);
  CASE_MSG_INFO() << "A.3: send_message to nonexistent node returned: " << ret << '\n';

  // Either send fails immediately or we get an error response
  if (ret == 0) {
    // Message was queued, pump and check for error response
    apps.pump_until([&]() { return g_upstream_test_ctx.forward_response_count > 0; }, std::chrono::seconds(5));
    if (g_upstream_test_ctx.forward_response_count > 0) {
      CASE_EXPECT_NE(0, g_upstream_test_ctx.last_forward_response_error);
    }
  } else {
    // Send failed immediately - this is also acceptable
    CASE_EXPECT_NE(0, ret);
  }
}

// ============================================================
// A.4: upstream_reconnect_then_send_success
// Handle set unready → messages go to pending queue → handle set ready → pending messages delivered.
// ============================================================
static void check_upstream_reconnect_then_send(bool reconnect_proxy) {
#if defined(NDEBUG)
  (void)reconnect_proxy;
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "test_access::set_unready() only available in Debug builds, skip"
                  << '\n';
  return;
#else
  reset_test_context();

  three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.pump_until(
      [&apps]() {
        auto bus1 = apps.node1.get_bus_node();
        auto bus3 = apps.node3.get_bus_node();
        return bus1 && bus1->get_upstream_endpoint() != nullptr && bus3 && bus3->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8));

  apps.inject_all_discovery();
  apps.setup_topology();
  apps.create_endpoints();

  // Wait for handles to be ready
  apps.pump_until_connected();

  // Set up message callback on node3
  apps.node3.set_evt_on_forward_request([](atframework::atapp::app &, const atframework::atapp::app::message_sender_t &,
                                           const atframework::atapp::app::message_t &msg) {
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_upstream_test_ctx.received_messages.emplace_back(received.data(), received.size());
    ++g_upstream_test_ctx.received_message_count;
    CASE_MSG_INFO() << "A.4: node3 received: " << received << '\n';
    return 0;
  });

  // First message: verify normal send works
  char msg_data[] = "before-disconnect-A4";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 400;
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node3.get_app_id(), 100, msg_span, &seq));

  apps.pump_until([&]() { return g_upstream_test_ctx.received_message_count >= 1; });
  CASE_EXPECT_EQ(1, g_upstream_test_ctx.received_message_count);

  const auto disconnected_id = reconnect_proxy ? apps.upstream.get_app_id() : apps.node3.get_app_id();
  auto n1_connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_connector != nullptr);
  if (n1_connector) {
    CASE_MSG_INFO() << "A.4: Setting handle unready to simulate disconnect..." << '\n';
    atapp::test_access::set_unready(n1_connector, disconnected_id);
  }

  // Second message: sent while handle is unready → should go to pending queue
  char msg_data2[] = "during-reconnect-A4";
  gsl::span<const unsigned char> msg_span2{reinterpret_cast<const unsigned char *>(msg_data2),
                                           static_cast<size_t>(strlen(msg_data2))};
  apps.node1.send_message(apps.node3.get_app_id(), 100, msg_span2, &seq);

  // Verify message is queued as pending
  auto *ep_node3 = apps.node1.get_endpoint(apps.node3.get_app_id());
  CASE_EXPECT_TRUE(ep_node3 != nullptr);
  if (ep_node3 != nullptr) {
    CASE_MSG_INFO() << "A.4: pending count during disconnect: " << ep_node3->get_pending_message_count() << '\n';
    CASE_EXPECT_GT(ep_node3->get_pending_message_count(), static_cast<size_t>(0));
  }

  // Only node3 has a pending message. Advance up to the final retry before exhaustion.
  auto restore_time =
      gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  if (n1_connector && ep_node3) {
    const auto limit = apps.node1.get_origin_configure().bus().reconnect_max_try_times();
    for (uint32_t i = 1; i < limit; ++i) {
      auto state = atapp::test_access::handle_info(n1_connector, disconnected_id);
      CASE_EXPECT_EQ(i, state.reconnect_retry_times);
      atapp::test_access::set_sys_now(state.reconnect_next_timepoint);
      apps.node1.tick();
    }
    auto waiting = atapp::test_access::handle_info(n1_connector, disconnected_id);
    CASE_EXPECT_TRUE(waiting.exists);
    CASE_EXPECT_EQ(limit, waiting.reconnect_retry_times);
    CASE_EXPECT_TRUE(ep_node3->has_connection_handle());
    CASE_EXPECT_TRUE(ep_node3->get_next_pending_message_timeout() > atapp::app::get_sys_now());
  }

  // Simulate reconnect by setting the handle back to ready
  if (n1_connector) {
    CASE_MSG_INFO() << "A.4: Setting handle ready to simulate reconnect..." << '\n';
    atapp::test_access::set_ready(n1_connector, disconnected_id);
    CASE_EXPECT_TRUE(atapp::test_access::handle_info(n1_connector, disconnected_id).timer_handle.expired());
  }

  // Pump to let pending messages be delivered via waker
  apps.pump_until([&]() { return g_upstream_test_ctx.received_message_count >= 2; });
  CASE_EXPECT_GE(g_upstream_test_ctx.received_message_count, 2);
  if (g_upstream_test_ctx.received_messages.size() >= 2) {
    CASE_EXPECT_EQ("during-reconnect-A4", g_upstream_test_ctx.received_messages[1]);
  }

  // Third message: after reconnection, should send directly without entering pending queue
  char msg_data3[] = "after-reconnect-A4";
  gsl::span<const unsigned char> msg_span3{reinterpret_cast<const unsigned char *>(msg_data3),
                                           static_cast<size_t>(strlen(msg_data3))};
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node3.get_app_id(), 100, msg_span3, &seq));

  // Verify the third message went directly (no pending queue growth)
  ep_node3 = apps.node1.get_endpoint(apps.node3.get_app_id());
  if (ep_node3 != nullptr) {
    CASE_MSG_INFO() << "A.4: pending count after post-reconnect send: " << ep_node3->get_pending_message_count()
                    << '\n';
    CASE_EXPECT_EQ(static_cast<size_t>(0), ep_node3->get_pending_message_count());
  }

  apps.pump_until([&]() { return g_upstream_test_ctx.received_message_count >= 3; });

  // All 3 messages should be received
  CASE_EXPECT_EQ(3, g_upstream_test_ctx.received_message_count);
  CASE_MSG_INFO() << "A.4: Total messages received: " << g_upstream_test_ctx.received_message_count << '\n';
#endif
}

CASE_TEST(atapp_upstream_forward, upstream_reconnect_then_send_success) { check_upstream_reconnect_then_send(false); }

CASE_TEST(atapp_upstream_forward, proxy_recovers_before_message_timeout) { check_upstream_reconnect_then_send(true); }

#if !defined(NDEBUG)
CASE_TEST(atapp_upstream_forward, redial_after_retry_exhaustion_with_pending_messages) {
  int received = 0;
  std::vector<std::string> payloads;
  three_node_apps apps;
  const bool initialized = apps.init_all();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;

  const auto proxy_id = apps.upstream.get_app_id();
  const auto target_id = apps.node3.get_app_id();
  auto connected = [&]() {
    return apps.node1.get_bus_node()->is_endpoint_available(proxy_id) &&
           apps.node3.get_bus_node()->is_endpoint_available(proxy_id);
  };
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  apps.inject_all_discovery();
  apps.setup_topology();
  apps.create_endpoints();
  apps.pump_until_connected();

  apps.node3.set_evt_on_forward_request(
      [&](atapp::app &, const atapp::app::message_sender_t &, const atapp::app::message_t &msg) {
        ++received;
        payloads.emplace_back(reinterpret_cast<const char *>(msg.data.data()), msg.data.size());
        return 0;
      });

  auto connector = apps.node1.get_atbus_connector();
  auto *ep_node3 = apps.node1.get_endpoint(target_id);
  CASE_EXPECT_TRUE(connector != nullptr && ep_node3 != nullptr);
  if (!connector || !ep_node3) return;

  auto restore_time =
      gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  apps.node1.tick();
  atapp::test_access::set_unready(connector, target_id);
  const unsigned char p1[] = "before-exhaust";
  CASE_EXPECT_EQ(0, apps.node1.send_message(target_id, 100, gsl::span<const unsigned char>{p1, sizeof(p1) - 1}));
  CASE_EXPECT_EQ(1u, ep_node3->get_pending_message_count());

  // The old handle can still be woken by its upstream, but has no active retry timer.
  const auto stopped = exhaust_pending_retries(apps.node1, target_id);
  CASE_EXPECT_EQ(proxy_id, stopped.proxy_bus_id);
  CASE_EXPECT_TRUE(ep_node3->has_connection_handle());
  CASE_EXPECT_TRUE(ep_node3->get_ready_connection_handle() == nullptr);
  CASE_EXPECT_EQ(1u, ep_node3->get_pending_message_count());

  // The next send must redial and deliver both the queued pending message and the new message.
  const unsigned char p2[] = "trigger-redial";
  CASE_EXPECT_EQ(0, apps.node1.send_message(target_id, 101, gsl::span<const unsigned char>{p2, sizeof(p2) - 1}));
  CASE_EXPECT_EQ(0u, atapp::test_access::retry_times(connector, target_id));
  CASE_EXPECT_TRUE(ep_node3->get_ready_connection_handle() != nullptr);
  apps.pump_until([&]() { return received >= 2; });
  CASE_EXPECT_EQ(2, received);
  if (payloads.size() == 2u) {
    CASE_EXPECT_EQ("before-exhaust", payloads[0]);
    CASE_EXPECT_EQ("trigger-redial", payloads[1]);
  }
}

CASE_TEST(atapp_upstream_forward, on_start_connect_cache_avoids_handle_address_aba) {
  three_node_apps apps;
  const bool initialized = apps.init_all();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;

  const auto proxy_id = apps.upstream.get_app_id();
  auto local = apps.node1.get_bus_node();
  auto remote = apps.upstream.get_bus_node();
  auto connected = [&]() {
    return local->is_endpoint_available(proxy_id) && remote->is_endpoint_available(apps.node1.get_app_id());
  };
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  apps.inject_all_discovery();
  apps.setup_topology();

  auto connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(connector != nullptr);
  if (!connector) return;
  auto ep = atapp::atapp_endpoint::create(apps.node1);
  atbus::channel::channel_address_t addr;
  atbus::channel::make_address("ipv4://127.0.0.1:21603", addr);

  // Disconnect upstream so on_start_connect fails without retaining handle.
  CASE_EXPECT_EQ(0, remote->disconnect(apps.node1.get_app_id()));
  CASE_EXPECT_EQ(0, local->disconnect(proxy_id));
  CASE_EXPECT_TRUE(local->get_upstream_endpoint() == nullptr);

  alignas(atapp::atapp_connection_handle) unsigned char storage[sizeof(atapp::atapp_connection_handle)];
  auto make_in_place_handle = [&storage]() {
    auto *raw = new (storage) atapp::atapp_connection_handle();
    return atapp::atapp_connection_handle::ptr_t(
        raw, [](atapp::atapp_connection_handle *p) { p->~atapp_connection_handle(); });
  };

  auto handle1 = make_in_place_handle();
  const void *first_addr = handle1.get();
  CASE_EXPECT_EQ(atapp::EN_ATAPP_ERR_NO_AVAILABLE_ADDRESS,
                 connector->on_start_connect(*apps.node3_discovery, *ep, addr, handle1));
  CASE_EXPECT_EQ(1, handle1.use_count());

  // Reconnect upstream without emitting any discovery or topology event.
  CASE_EXPECT_EQ(0, local->connect(apps.node1.get_origin_configure().bus().proxy()));
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;

  // Same live handle still hits intra-call dedup cache.
  CASE_EXPECT_EQ(atapp::EN_ATAPP_ERR_NO_AVAILABLE_ADDRESS,
                 connector->on_start_connect(*apps.node3_discovery, *ep, addr, handle1));

  // Destroy handle1 and construct handle2 at the exact same memory address (ABA).
  handle1.reset();
  auto handle2 = make_in_place_handle();
  CASE_EXPECT_EQ(first_addr, handle2.get());
  auto cleanup_handle2 = gsl::finally([&]() {
    if (handle2) {
      connector->on_close_connection(*handle2);
      handle2.reset();
    }
  });
  CASE_EXPECT_EQ(0, connector->on_start_connect(*apps.node3_discovery, *ep, addr, handle2));
  CASE_EXPECT_GT(handle2.use_count(), 1);
  CASE_EXPECT_TRUE(handle2->is_ready());
}
#endif

// ============================================================
// A.5: upstream_retry_exceed_limit_fail
// Handle set unready → message queued as pending → advance time past retry limits →
// verify forward_response callback fires with error (pending message fails).
// ============================================================
CASE_TEST(atapp_upstream_forward, upstream_retry_exceed_limit_fail) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_test_context();

  three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.pump_until(
      [&apps]() {
        auto bus1 = apps.node1.get_bus_node();
        auto bus3 = apps.node3.get_bus_node();
        return bus1 && bus1->get_upstream_endpoint() != nullptr && bus3 && bus3->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8));

  apps.inject_all_discovery();
  apps.setup_topology();
  apps.create_endpoints();

  apps.pump_until_connected();

  // Setup forward response callback
  apps.node1.set_evt_on_forward_response([&apps](atframework::atapp::app &,
                                                 const atframework::atapp::app::message_sender_t &sender,
                                                 const atframework::atapp::app::message_t &, int32_t error_code) {
    CASE_EXPECT_EQ(apps.node3.get_app_id(), sender.id);
    CASE_EXPECT_EQ(apps.node3.get_app_name(), sender.name);
    g_upstream_test_ctx.last_forward_response_error = error_code;
    ++g_upstream_test_ctx.forward_response_count;
    CASE_MSG_INFO() << "A.5: forward response error_code=" << error_code << '\n';
    return 0;
  });

  // Simulate disconnect: set node3's handle to unready on node1
  auto n1_connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_connector != nullptr);
  if (n1_connector) {
    // Sync jiffies timer to current time before adding connection timers,
    // ensuring add_custom_timer computes correct delta from get_last_tick().
    apps.node1.tick();

    atapp::test_access::set_unready(n1_connector, apps.node3.get_app_id());
    // Also remove topology to set kLostTopology flag.  The timer callback checks
    // kLostTopology FIRST and removes the handle when lost_topology_timeout (32s)
    // is exceeded, even if on_update_endpoint re-readies it via the shared event loop.
    n1_connector->remove_topology_peer(apps.node3.get_app_id());
  }

  // Verify handle is unready
  auto *ep_node3 = apps.node1.get_endpoint(apps.node3.get_app_id());
  CASE_EXPECT_TRUE(ep_node3 != nullptr);
  if (ep_node3 != nullptr) {
    CASE_EXPECT_TRUE(ep_node3->get_ready_connection_handle() == nullptr);
    CASE_MSG_INFO() << "A.5: node3 handle exists=" << ep_node3->has_connection_handle()
                    << " ready=" << (ep_node3->get_ready_connection_handle() != nullptr) << '\n';
  }

  // Send a message — should go to pending queue since handle is unready
  char msg_data[] = "will-fail-A5";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 500;
  apps.node1.send_message(apps.node3.get_app_id(), 100, msg_span, &seq);

  // Verify message was queued as pending
  ep_node3 = apps.node1.get_endpoint(apps.node3.get_app_id());
  if (ep_node3 != nullptr) {
    CASE_MSG_INFO() << "A.5: pending count=" << ep_node3->get_pending_message_count() << '\n';
    CASE_EXPECT_GT(ep_node3->get_pending_message_count(), static_cast<size_t>(0));
  }

  // Advance time past retry limits and message_timeout.
  // Config: reconnect_start_interval=2s, reconnect_max_try_times=2,
  //         lost_topology_timeout=32s, message_timeout=8s
  // Only call tick() — no run_noblock() — to avoid shared uv_default_loop()
  // I/O processing that triggers set_handle_ready() cascade from other apps,
  // which resets reconnect_retry_times to 0 and prevents retry-exceed removal.
  // tick() processes both:
  //   step 3: process_internal_events → endpoint_waker → pending msg timeout
  //   step 4: process_custom_timers  → connection handle timer → retry-exceed
  auto now = atframework::atapp::app::get_sys_now();
  bool handle_removed = false;

  // Diagnostic: log initial state
  if (n1_connector) {
    auto dbg = atapp::test_access::handle_info(n1_connector, apps.node3.get_app_id());
    auto ms_pending = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.pending_timer_timeout - now).count();
    auto ms_lost = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.lost_topology_timeout - now).count();
    auto ms_reconn = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.reconnect_next_timepoint - now).count();
    CASE_MSG_INFO() << "A.5 DIAG @0ms: exists=" << dbg.exists << " flags=0x" << std::hex << dbg.flags << std::dec
                    << " retry=" << dbg.reconnect_retry_times << " timer_expired=" << dbg.timer_handle.expired()
                    << " pending_timeout=" << ms_pending << "ms lost_timeout=" << ms_lost
                    << "ms reconn_next=" << ms_reconn << "ms proxy=0x" << std::hex << dbg.proxy_bus_id << std::dec
                    << " proxy_for=" << dbg.proxy_for_count << " timer_err=" << dbg.last_update_timer_error
                    << " sizeof_time_t=" << sizeof(time_t) << '\n';
  }

  for (int i = 1; i <= 1000; ++i) {
    atframework::atapp::test_access::set_sys_now(now + std::chrono::milliseconds(i * 50));
    apps.node1.tick();
    // The first timeout must preserve the handle for the remaining message.
    if (i == 20) {
      ++seq;
      CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node3.get_app_id(), 100, msg_span, &seq));
    }
    if (!handle_removed && n1_connector && !atapp::test_access::has_handle(n1_connector, apps.node3.get_app_id())) {
      CASE_EXPECT_EQ(2, g_upstream_test_ctx.forward_response_count);
      handle_removed = true;
      CASE_MSG_INFO() << "A.5: handle removed after " << i * 50 << "ms" << '\n';
    }
    // Periodic diagnostic: every 20 iterations (1s)
    if (!handle_removed && n1_connector && (i % 20 == 0)) {
      auto dbg = atapp::test_access::handle_info(n1_connector, apps.node3.get_app_id());
      auto elapsed = i * 50;
      auto cur = now + std::chrono::milliseconds(elapsed);
      auto ms_pending = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.pending_timer_timeout - cur).count();
      auto ms_lost = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.lost_topology_timeout - cur).count();
      auto ms_reconn =
          std::chrono::duration_cast<std::chrono::milliseconds>(dbg.reconnect_next_timepoint - cur).count();
      CASE_MSG_INFO() << "A.5 DIAG @" << elapsed << "ms: exists=" << dbg.exists << " flags=0x" << std::hex << dbg.flags
                      << std::dec << " retry=" << dbg.reconnect_retry_times
                      << " timer_expired=" << dbg.timer_handle.expired() << " pending_timeout=" << ms_pending
                      << "ms lost_timeout=" << ms_lost << "ms reconn_next=" << ms_reconn << "ms proxy=0x" << std::hex
                      << dbg.proxy_bus_id << std::dec << " proxy_for=" << dbg.proxy_for_count
                      << " fwd_resp=" << g_upstream_test_ctx.forward_response_count << '\n';
    }
    if (handle_removed && g_upstream_test_ctx.forward_response_count >= 2) {
      break;
    }
  }

  // Diagnostic: log final state if handle was NOT removed
  if (!handle_removed && n1_connector) {
    auto dbg = atapp::test_access::handle_info(n1_connector, apps.node3.get_app_id());
    auto cur = now + std::chrono::milliseconds(1000 * 50);
    auto ms_pending = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.pending_timer_timeout - cur).count();
    auto ms_lost = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.lost_topology_timeout - cur).count();
    auto ms_reconn = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.reconnect_next_timepoint - cur).count();
    CASE_MSG_INFO() << "A.5 DIAG FINAL: exists=" << dbg.exists << " flags=0x" << std::hex << dbg.flags << std::dec
                    << " retry=" << dbg.reconnect_retry_times << " timer_expired=" << dbg.timer_handle.expired()
                    << " pending_timeout=" << ms_pending << "ms lost_timeout=" << ms_lost
                    << "ms reconn_next=" << ms_reconn << "ms proxy=0x" << std::hex << dbg.proxy_bus_id << std::dec
                    << " proxy_for=" << dbg.proxy_for_count
                    << " fwd_resp=" << g_upstream_test_ctx.forward_response_count << '\n';
  }

  // Check whether forward response was triggered
  CASE_MSG_INFO() << "A.5: forward response count=" << g_upstream_test_ctx.forward_response_count << '\n';
  CASE_EXPECT_EQ(2, g_upstream_test_ctx.forward_response_count);
  if (g_upstream_test_ctx.forward_response_count > 0) {
    CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_upstream_test_ctx.last_forward_response_error);
    CASE_MSG_INFO() << "A.5: last error_code=" << g_upstream_test_ctx.last_forward_response_error << '\n';
  }

  // The last timeout releases the stopped handle even with a later lost-topology deadline.
  CASE_EXPECT_TRUE(handle_removed);

  apps.node1.set_evt_on_forward_response(nullptr);
  // Restore system time
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
}

// ============================================================
// A.6: upstream_retry_timeout_downstream_cleanup
// Upstream goes down, retry timeout triggers downstream pending
// message failure and downstream handle cleanup.
// ============================================================
CASE_TEST(atapp_upstream_forward, upstream_retry_timeout_downstream_cleanup) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_test_context();

  three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.pump_until(
      [&apps]() {
        auto bus1 = apps.node1.get_bus_node();
        auto bus3 = apps.node3.get_bus_node();
        return bus1 && bus1->get_upstream_endpoint() != nullptr && bus3 && bus3->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8));

  apps.inject_all_discovery();
  apps.setup_topology();
  apps.create_endpoints();

  apps.pump_until_connected();

  // Track forward response errors
  apps.node1.set_evt_on_forward_response([](atframework::atapp::app &,
                                            const atframework::atapp::app::message_sender_t &,
                                            const atframework::atapp::app::message_t &, int32_t error_code) {
    g_upstream_test_ctx.last_forward_response_error = error_code;
    ++g_upstream_test_ctx.forward_response_count;
    CASE_MSG_INFO() << "A.6: forward response error_code=" << error_code << '\n';
    return 0;
  });

  // Use debug API to set handle unready (simulates upstream disconnect)
  // test_access::set_unready also starts the reconnect timer
  auto n1_connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_connector != nullptr);
  if (n1_connector) {
    // Sync jiffies timer to current time before adding connection timers
    apps.node1.tick();

    atapp::test_access::set_unready(n1_connector, apps.node3.get_app_id());
    // Also remove topology to set kLostTopology flag.
    n1_connector->remove_topology_peer(apps.node3.get_app_id());
  }

  // Verify: handle exists, not ready, reconnect_retry_times incremented to 1
  // test_access::set_unready -> set_handle_unready -> setup_reconnect_timer -> retry 0→1, timer at T+2s
  if (n1_connector) {
    CASE_EXPECT_TRUE(atapp::test_access::has_handle(n1_connector, apps.node3.get_app_id()));
    CASE_EXPECT_FALSE(atapp::test_access::is_ready(n1_connector, apps.node3.get_app_id()));
    CASE_EXPECT_GE(atapp::test_access::retry_times(n1_connector, apps.node3.get_app_id()), 1);
  }

  auto *ep_node3 = apps.node1.get_endpoint(apps.node3.get_app_id());
  CASE_EXPECT_TRUE(ep_node3 != nullptr);
  if (ep_node3 != nullptr) {
    CASE_EXPECT_TRUE(ep_node3->get_ready_connection_handle() == nullptr);
  }

  // Send message — should be queued as pending since handle is unready
  char msg_data[] = "pending-cleanup-A6";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 600;
  apps.node1.send_message(apps.node3.get_app_id(), 100, msg_span, &seq);

  // Advance time past retry limits and message_timeout.
  // Only call tick() — no run_noblock() — to avoid shared uv_default_loop()
  // I/O processing that triggers set_handle_ready() cascade.
  auto now = atframework::atapp::app::get_sys_now();
  bool handle_removed = false;

  // Diagnostic: log initial state
  if (n1_connector) {
    auto dbg = atapp::test_access::handle_info(n1_connector, apps.node3.get_app_id());
    auto ms_pending = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.pending_timer_timeout - now).count();
    auto ms_lost = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.lost_topology_timeout - now).count();
    auto ms_reconn = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.reconnect_next_timepoint - now).count();
    CASE_MSG_INFO() << "A.6 DIAG @0ms: exists=" << dbg.exists << " flags=0x" << std::hex << dbg.flags << std::dec
                    << " retry=" << dbg.reconnect_retry_times << " timer_expired=" << dbg.timer_handle.expired()
                    << " pending_timeout=" << ms_pending << "ms lost_timeout=" << ms_lost
                    << "ms reconn_next=" << ms_reconn << "ms proxy=0x" << std::hex << dbg.proxy_bus_id << std::dec
                    << " proxy_for=" << dbg.proxy_for_count << " timer_err=" << dbg.last_update_timer_error << '\n';
  }

  for (int i = 1; i <= 1000; ++i) {
    atframework::atapp::test_access::set_sys_now(now + std::chrono::milliseconds(i * 50));
    apps.node1.tick();
    if (!handle_removed && n1_connector && !atapp::test_access::has_handle(n1_connector, apps.node3.get_app_id())) {
      handle_removed = true;
      CASE_MSG_INFO() << "A.6: handle removed after " << i * 50 << "ms" << '\n';
    }
    // Periodic diagnostic: every 20 iterations (1s)
    if (!handle_removed && n1_connector && (i % 20 == 0)) {
      auto dbg = atapp::test_access::handle_info(n1_connector, apps.node3.get_app_id());
      auto elapsed = i * 50;
      auto cur = now + std::chrono::milliseconds(elapsed);
      auto ms_pending = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.pending_timer_timeout - cur).count();
      auto ms_lost = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.lost_topology_timeout - cur).count();
      auto ms_reconn =
          std::chrono::duration_cast<std::chrono::milliseconds>(dbg.reconnect_next_timepoint - cur).count();
      CASE_MSG_INFO() << "A.6 DIAG @" << elapsed << "ms: exists=" << dbg.exists << " flags=0x" << std::hex << dbg.flags
                      << std::dec << " retry=" << dbg.reconnect_retry_times
                      << " timer_expired=" << dbg.timer_handle.expired() << " pending_timeout=" << ms_pending
                      << "ms lost_timeout=" << ms_lost << "ms reconn_next=" << ms_reconn << "ms proxy=0x" << std::hex
                      << dbg.proxy_bus_id << std::dec << " proxy_for=" << dbg.proxy_for_count
                      << " fwd_resp=" << g_upstream_test_ctx.forward_response_count << '\n';
    }
    if (handle_removed && g_upstream_test_ctx.forward_response_count > 0) {
      break;
    }
  }

  // Diagnostic: log final state if handle was NOT removed
  if (!handle_removed && n1_connector) {
    auto dbg = atapp::test_access::handle_info(n1_connector, apps.node3.get_app_id());
    auto cur = now + std::chrono::milliseconds(1000 * 50);
    auto ms_pending = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.pending_timer_timeout - cur).count();
    auto ms_lost = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.lost_topology_timeout - cur).count();
    auto ms_reconn = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.reconnect_next_timepoint - cur).count();
    CASE_MSG_INFO() << "A.6 DIAG FINAL: exists=" << dbg.exists << " flags=0x" << std::hex << dbg.flags << std::dec
                    << " retry=" << dbg.reconnect_retry_times << " timer_expired=" << dbg.timer_handle.expired()
                    << " pending_timeout=" << ms_pending << "ms lost_timeout=" << ms_lost
                    << "ms reconn_next=" << ms_reconn << "ms proxy=0x" << std::hex << dbg.proxy_bus_id << std::dec
                    << " proxy_for=" << dbg.proxy_for_count
                    << " fwd_resp=" << g_upstream_test_ctx.forward_response_count << '\n';
  }

  // Verify forward response error was triggered
  CASE_EXPECT_GT(g_upstream_test_ctx.forward_response_count, 0);
  if (g_upstream_test_ctx.forward_response_count > 0) {
    CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_upstream_test_ctx.last_forward_response_error);
  }

  // Once the queue expires the stopped handle is removed.
  CASE_EXPECT_TRUE(handle_removed);

  // After GC timeout (endpoint_gc_timeout default=60s), verify endpoint is cleaned up.
  atframework::atapp::test_access::set_sys_now(now + std::chrono::seconds(200));
  apps.node1.tick();

  ep_node3 = apps.node1.get_endpoint(apps.node3.get_app_id());
  CASE_EXPECT_TRUE(!ep_node3);

  // Reset time using real system clock
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
}

// ============================================================
// A.7: upstream_topology_offline_pending_fail
// Remove topology peer, advance time past lost_topology_timeout,
// handle should be force-removed and pending messages fail.
// ============================================================
CASE_TEST(atapp_upstream_forward, upstream_topology_offline_pending_fail) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_test_context();

  three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  atapp_unit_test_set_print_log_level(atfw::util::log::log_level::kDebug);
  auto log_guard = gsl::finally([]() { atapp_unit_test_set_print_log_level(atfw::util::log::log_level::kDisabled); });

  apps.pump_until(
      [&apps]() {
        auto bus1 = apps.node1.get_bus_node();
        auto bus3 = apps.node3.get_bus_node();
        return bus1 && bus1->get_upstream_endpoint() != nullptr && bus3 && bus3->get_upstream_endpoint() != nullptr;
      },
      std::chrono::seconds(8));

  apps.inject_all_discovery();
  apps.setup_topology();
  apps.create_endpoints();

  apps.pump_until_connected();

  // Setup response callback
  apps.node1.set_evt_on_forward_response([](atframework::atapp::app &,
                                            const atframework::atapp::app::message_sender_t &,
                                            const atframework::atapp::app::message_t &, int32_t error_code) {
    g_upstream_test_ctx.last_forward_response_error = error_code;
    ++g_upstream_test_ctx.forward_response_count;
    CASE_MSG_INFO() << "A.7: forward response error_code=" << error_code << '\n';
    return 0;
  });

  auto n1_connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_connector != nullptr);

  // Verify the handle exists and is valid before topology removal
  if (n1_connector) {
    CASE_EXPECT_TRUE(atapp::test_access::has_handle(n1_connector, apps.node3.get_app_id()));
    CASE_MSG_INFO() << "A.7: has_connection_handle before remove: "
                    << atapp::test_access::has_handle(n1_connector, apps.node3.get_app_id()) << '\n';
  }

  // Remove topology for node3 on node1 → sets kLostTopology flag
  if (n1_connector) {
    // Sync jiffies timer to current time before adding connection timers
    apps.node1.tick();

    n1_connector->remove_topology_peer(apps.node3.get_app_id());
  }

  // Handle should still exist after topology removal (kLostTopology set but handle not removed yet)
  if (n1_connector) {
    CASE_EXPECT_TRUE(atapp::test_access::has_handle(n1_connector, apps.node3.get_app_id()));
    CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_connector, apps.node3.get_app_id()));
    CASE_MSG_INFO() << "A.7: has_connection_handle after remove_topology_peer: "
                    << atapp::test_access::has_handle(n1_connector, apps.node3.get_app_id())
                    << ", has_lost_topology_flag: "
                    << atapp::test_access::has_lost_topology(n1_connector, apps.node3.get_app_id()) << '\n';
  }

  // Now simulate the handle becoming unready (e.g., connection failure after topology loss)
  if (n1_connector) {
    atapp::test_access::set_unready(n1_connector, apps.node3.get_app_id());
  }

  // Verify handle is unready
  auto *ep_node3 = apps.node1.get_endpoint(apps.node3.get_app_id());
  CASE_EXPECT_TRUE(ep_node3 != nullptr);
  if (ep_node3 != nullptr) {
    CASE_EXPECT_TRUE(ep_node3->get_ready_connection_handle() == nullptr);
    CASE_MSG_INFO() << "A.7: node3 handle ready=" << (ep_node3->get_ready_connection_handle() != nullptr) << '\n';
  }

  // Send a message — should be queued as pending
  char msg_data[] = "topology-offline-A7";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 700;
  apps.node1.send_message(apps.node3.get_app_id(), 100, msg_span, &seq);

  // Advance time past reconnect retries and message_timeout.
  // Only call tick() — no run_noblock() — to avoid shared uv_default_loop()
  // I/O processing that triggers set_handle_ready() cascade.
  auto now = atframework::atapp::app::get_sys_now();
  bool handle_removed = false;

  // Diagnostic: log initial state
  if (n1_connector) {
    auto dbg = atapp::test_access::handle_info(n1_connector, apps.node3.get_app_id());
    auto ms_pending = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.pending_timer_timeout - now).count();
    auto ms_lost = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.lost_topology_timeout - now).count();
    auto ms_reconn = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.reconnect_next_timepoint - now).count();
    CASE_MSG_INFO() << "A.7 DIAG @0ms: exists=" << dbg.exists << " flags=0x" << std::hex << dbg.flags << std::dec
                    << " retry=" << dbg.reconnect_retry_times << " timer_expired=" << dbg.timer_handle.expired()
                    << " pending_timeout=" << ms_pending << "ms lost_timeout=" << ms_lost
                    << "ms reconn_next=" << ms_reconn << "ms proxy=0x" << std::hex << dbg.proxy_bus_id << std::dec
                    << " proxy_for=" << dbg.proxy_for_count << " timer_err=" << dbg.last_update_timer_error << '\n';
  }

  for (int i = 1; i <= 1000; ++i) {
    atframework::atapp::test_access::set_sys_now(now + std::chrono::milliseconds(i * 50));
    apps.node1.tick();
    if (!handle_removed && n1_connector && !atapp::test_access::has_handle(n1_connector, apps.node3.get_app_id())) {
      handle_removed = true;
      CASE_MSG_INFO() << "A.7: handle removed after " << i * 50 << "ms" << '\n';
    }
    // Periodic diagnostic: every 20 iterations (1s)
    if (!handle_removed && n1_connector && (i % 20 == 0)) {
      auto dbg = atapp::test_access::handle_info(n1_connector, apps.node3.get_app_id());
      auto elapsed = i * 50;
      auto cur = now + std::chrono::milliseconds(elapsed);
      auto ms_pending = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.pending_timer_timeout - cur).count();
      auto ms_lost = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.lost_topology_timeout - cur).count();
      auto ms_reconn =
          std::chrono::duration_cast<std::chrono::milliseconds>(dbg.reconnect_next_timepoint - cur).count();
      CASE_MSG_INFO() << "A.7 DIAG @" << elapsed << "ms: exists=" << dbg.exists << " flags=0x" << std::hex << dbg.flags
                      << std::dec << " retry=" << dbg.reconnect_retry_times
                      << " timer_expired=" << dbg.timer_handle.expired() << " pending_timeout=" << ms_pending
                      << "ms lost_timeout=" << ms_lost << "ms reconn_next=" << ms_reconn << "ms proxy=0x" << std::hex
                      << dbg.proxy_bus_id << std::dec << " proxy_for=" << dbg.proxy_for_count
                      << " fwd_resp=" << g_upstream_test_ctx.forward_response_count << '\n';
    }
    if (handle_removed && g_upstream_test_ctx.forward_response_count > 0) {
      break;
    }
  }

  // Diagnostic: log final state if handle was NOT removed
  if (!handle_removed && n1_connector) {
    auto dbg = atapp::test_access::handle_info(n1_connector, apps.node3.get_app_id());
    auto cur = now + std::chrono::milliseconds(1000 * 50);
    auto ms_pending = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.pending_timer_timeout - cur).count();
    auto ms_lost = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.lost_topology_timeout - cur).count();
    auto ms_reconn = std::chrono::duration_cast<std::chrono::milliseconds>(dbg.reconnect_next_timepoint - cur).count();
    CASE_MSG_INFO() << "A.7 DIAG FINAL: exists=" << dbg.exists << " flags=0x" << std::hex << dbg.flags << std::dec
                    << " retry=" << dbg.reconnect_retry_times << " timer_expired=" << dbg.timer_handle.expired()
                    << " pending_timeout=" << ms_pending << "ms lost_timeout=" << ms_lost
                    << "ms reconn_next=" << ms_reconn << "ms proxy=0x" << std::hex << dbg.proxy_bus_id << std::dec
                    << " proxy_for=" << dbg.proxy_for_count
                    << " fwd_resp=" << g_upstream_test_ctx.forward_response_count << '\n';
  }

  // Verify forward response error was triggered (pending message failed)
  CASE_MSG_INFO() << "A.7: forward response count=" << g_upstream_test_ctx.forward_response_count << '\n';
  CASE_EXPECT_GT(g_upstream_test_ctx.forward_response_count, 0);
  if (g_upstream_test_ctx.forward_response_count > 0) {
    CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_upstream_test_ctx.last_forward_response_error);
    CASE_MSG_INFO() << "A.7: last error_code=" << g_upstream_test_ctx.last_forward_response_error << '\n';
  }

  // After retry exhaustion + lost_topology_timeout, handle should be removed
  CASE_EXPECT_TRUE(handle_removed);

  // Advance time past endpoint GC timeout (default 60s) to verify endpoint cleanup
  atframework::atapp::test_access::set_sys_now(now + std::chrono::seconds(180));
  apps.node1.tick();

  ep_node3 = apps.node1.get_endpoint(apps.node3.get_app_id());
  CASE_EXPECT_TRUE(ep_node3 == nullptr);
  CASE_MSG_INFO() << "A.7: node3 endpoint after GC: " << (ep_node3 ? "exists" : "null") << '\n';

  // Reset time using real system clock
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
}

// ============================================================
// A.8: upstream_topology_change_new_upstream
// update_topology_peer switches to a new upstream,
// verifying the proxy_bus_id changes between sends via debug API.
// ============================================================
CASE_TEST(atapp_upstream_forward, upstream_topology_change_new_upstream) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "test_access::proxy_bus_id() only available in Debug builds, skip"
                  << '\n';
  return;
#else
  reset_test_context();

  // Scenario: old upstream(0x102) goes offline, new upstream(0x104) takes over
  // on the same listen address (:21602). bus_id changes from 0x102 to 0x104.
  // Node3 is unchanged — it always connects to proxy :21602.
  //
  // Phase 1: node1(0x101) → upstream(0x102, :21602) ← node3(0x103)
  //   Send message → direct_source_id = 0x102
  //
  // Phase 2: upstream(0x102) stops; new_upstream(0x104) starts on :21602
  //   node1 and node3 auto-reconnect → connected to 0x104
  //   Send message → direct_source_id = 0x104

  std::string conf1 = get_test_conf_path("atapp_test_upstream_1.yaml");
  std::string conf2 = get_test_conf_path("atapp_test_upstream_2.yaml");
  std::string conf3 = get_test_conf_path("atapp_test_upstream_3.yaml");
  std::string conf4 = get_test_conf_path("atapp_test_upstream_4.yaml");

  if (check_and_skip_if_missing(conf1)) return;
  if (check_and_skip_if_missing(conf2)) return;
  if (check_and_skip_if_missing(conf3)) return;
  if (check_and_skip_if_missing(conf4)) return;

  atframework::atapp::app node1;
  atframework::atapp::app node3;
  uint64_t old_upstream_id = 0;

  // ---- Phase 1: upstream(0x102) on :21602 ----
  {
    atframework::atapp::app upstream_app;
    const char *args_up[] = {"upstream", "-c", conf2.c_str(), "start"};
    CASE_EXPECT_EQ(0, upstream_app.init(nullptr, 4, args_up, nullptr));
    old_upstream_id = upstream_app.get_app_id();

    const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
    CASE_EXPECT_EQ(0, node1.init(nullptr, 4, args1, nullptr));

    const char *args3[] = {"node3", "-c", conf3.c_str(), "start"};
    CASE_EXPECT_EQ(0, node3.init(nullptr, 4, args3, nullptr));

    auto pump_phase1 = [&](const std::function<bool()> &cond, std::chrono::seconds timeout = std::chrono::seconds(8)) {
      auto start = atfw::util::time::time_utility::sys_now();
      auto end = start + timeout;
      while (!cond() && atfw::util::time::time_utility::sys_now() < end) {
        upstream_app.run_noblock();
        node1.run_noblock();
        node3.run_noblock();
        atfw::util::time::time_utility::update();
      }
    };

    pump_phase1([&]() {
      auto b1 = node1.get_bus_node();
      auto b3 = node3.get_bus_node();
      return b1 && b1->get_upstream_endpoint() != nullptr && b3 && b3->get_upstream_endpoint() != nullptr;
    });

    // Create discoveries
    auto node1_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    auto upstream_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    auto node3_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();

    {
      atapp::protocol::atapp_discovery info;
      node1.pack(info);
      node1_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }
    {
      atapp::protocol::atapp_discovery info;
      upstream_app.pack(info);
      upstream_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }
    {
      atapp::protocol::atapp_discovery info;
      node3.pack(info);
      node3_disc->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }

    atframework::atapp::app *apps[] = {&node1, &upstream_app, &node3};
    atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> discs[] = {node1_disc, upstream_disc, node3_disc};
    for (auto *app : apps) {
      for (auto &disc : discs) {
        app->get_service_discovery_module()->get_global_discovery().add_node(disc);
      }
    }

    // Bus topology registries
    auto bus_up = upstream_app.get_bus_node();
    auto bus1 = node1.get_bus_node();
    auto bus3 = node3.get_bus_node();

    if (bus_up && bus_up->get_topology_registry()) {
      bus_up->get_topology_registry()->update_peer(node1.get_app_id(), upstream_app.get_app_id(), nullptr);
      bus_up->get_topology_registry()->update_peer(node3.get_app_id(), upstream_app.get_app_id(), nullptr);
    }
    if (bus1 && bus1->get_topology_registry()) {
      bus1->get_topology_registry()->update_peer(upstream_app.get_app_id(), 0, nullptr);
      bus1->get_topology_registry()->update_peer(node3.get_app_id(), upstream_app.get_app_id(), nullptr);
    }
    if (bus3 && bus3->get_topology_registry()) {
      bus3->get_topology_registry()->update_peer(upstream_app.get_app_id(), 0, nullptr);
      bus3->get_topology_registry()->update_peer(node1.get_app_id(), upstream_app.get_app_id(), nullptr);
    }

    // Create endpoints
    CASE_EXPECT_TRUE(node1.mutable_endpoint(upstream_disc));
    CASE_EXPECT_TRUE(node1.mutable_endpoint(node3_disc));
    CASE_EXPECT_TRUE(upstream_app.mutable_endpoint(node1_disc));
    CASE_EXPECT_TRUE(upstream_app.mutable_endpoint(node3_disc));
    CASE_EXPECT_TRUE(node3.mutable_endpoint(node1_disc));
    CASE_EXPECT_TRUE(node3.mutable_endpoint(upstream_disc));

    // Connector topologies
    auto up_conn = upstream_app.get_atbus_connector();
    if (up_conn) {
      up_conn->update_topology_peer(node1.get_app_id(), upstream_app.get_app_id(), nullptr);
      up_conn->update_topology_peer(node3.get_app_id(), upstream_app.get_app_id(), nullptr);
    }
    auto n1_conn = node1.get_atbus_connector();
    if (n1_conn) {
      n1_conn->update_topology_peer(upstream_app.get_app_id(), 0, nullptr);
      n1_conn->update_topology_peer(node3.get_app_id(), upstream_app.get_app_id(), nullptr);
    }
    auto n3_conn = node3.get_atbus_connector();
    if (n3_conn) {
      n3_conn->update_topology_peer(upstream_app.get_app_id(), 0, nullptr);
      n3_conn->update_topology_peer(node1.get_app_id(), upstream_app.get_app_id(), nullptr);
    }

    // Wait for node3 handle to be ready on node1
    pump_phase1([&]() {
      auto *ep = node1.get_endpoint(node3.get_app_id());
      return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
    });

    // Set up receive callback on node3 (persists across phases)
    node3.set_evt_on_forward_request([](atframework::atapp::app &,
                                        const atframework::atapp::app::message_sender_t &sender,
                                        const atframework::atapp::app::message_t &msg) {
      auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
      g_upstream_test_ctx.received_messages.emplace_back(received.data(), received.size());
      g_upstream_test_ctx.received_direct_source_ids.push_back(sender.direct_source_id);
      ++g_upstream_test_ctx.received_message_count;
      CASE_MSG_INFO() << "A.8: node3 received: " << received << ", direct_source_id=0x" << std::hex
                      << sender.direct_source_id << std::dec << '\n';
      return 0;
    });

    // Send first message: relayed by upstream(0x102), direct_source_id = 0x102
    char msg_data[] = "before-upstream-switch-A8";
    gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                            static_cast<size_t>(strlen(msg_data))};
    uint64_t seq = 800;
    CASE_EXPECT_EQ(0, node1.send_message(node3.get_app_id(), 100, msg_span, &seq));

    pump_phase1([&]() { return g_upstream_test_ctx.received_message_count >= 1; });
    CASE_EXPECT_EQ(1, g_upstream_test_ctx.received_message_count);

    // upstream_app goes out of scope → destructor releases port :21602
  }

  // Let node1 and node3 process disconnect events
  for (int i = 0; i < 10; ++i) {
    node1.run_noblock();
    node3.run_noblock();
    CASE_THREAD_SLEEP_MS(10);
  }

  // ---- Phase 2: new_upstream(0x104) takes over on :21602 ----
  atframework::atapp::app new_upstream;
  const char *args4[] = {"new_upstream", "-c", conf4.c_str(), "start"};
  CASE_EXPECT_EQ(0, new_upstream.init(nullptr, 4, args4, nullptr));

  auto pump_phase2 = [&](const std::function<bool()> &cond, std::chrono::seconds timeout = std::chrono::seconds(8)) {
    auto start = atfw::util::time::time_utility::sys_now();
    auto end = start + timeout;
    while (!cond() && atfw::util::time::time_utility::sys_now() < end) {
      new_upstream.run_noblock();
      node1.run_noblock();
      node3.run_noblock();
      atfw::util::time::time_utility::update();
    }
  };

  // Wait for node1 and node3 to auto-reconnect to :21602 (now 0x104)
  pump_phase2([&]() {
    auto b1 = node1.get_bus_node();
    auto b3 = node3.get_bus_node();
    return b1 && b1->get_upstream_endpoint() != nullptr && b3 && b3->get_upstream_endpoint() != nullptr;
  });

  // Verify reconnection to 0x104
  {
    auto b1 = node1.get_bus_node();
    auto b3 = node3.get_bus_node();
    if (b1 && b1->get_upstream_endpoint()) {
      CASE_EXPECT_EQ(new_upstream.get_app_id(), b1->get_upstream_endpoint()->get_id());
    }
    if (b3 && b3->get_upstream_endpoint()) {
      CASE_EXPECT_EQ(new_upstream.get_app_id(), b3->get_upstream_endpoint()->get_id());
    }
  }

  // Create discovery for new_upstream and re-create for node1/node3
  auto new_up_disc = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto node1_disc2 = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto node3_disc2 = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();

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
    node3.pack(info);
    node3_disc2->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }

  node1.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  node3.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(new_up_disc);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(node1_disc2);
  new_upstream.get_service_discovery_module()->get_global_discovery().add_node(node3_disc2);

  // Update bus topology registries for the new upstream
  auto bus1 = node1.get_bus_node();
  auto bus3 = node3.get_bus_node();
  auto bus_nu = new_upstream.get_bus_node();

  if (bus1 && bus1->get_topology_registry()) {
    bus1->get_topology_registry()->update_peer(new_upstream.get_app_id(), 0, nullptr);
    bus1->get_topology_registry()->update_peer(node3.get_app_id(), new_upstream.get_app_id(), nullptr);
  }
  if (bus3 && bus3->get_topology_registry()) {
    bus3->get_topology_registry()->update_peer(new_upstream.get_app_id(), 0, nullptr);
    bus3->get_topology_registry()->update_peer(node1.get_app_id(), new_upstream.get_app_id(), nullptr);
  }
  if (bus_nu && bus_nu->get_topology_registry()) {
    bus_nu->get_topology_registry()->update_peer(node1.get_app_id(), new_upstream.get_app_id(), nullptr);
    bus_nu->get_topology_registry()->update_peer(node3.get_app_id(), new_upstream.get_app_id(), nullptr);
  }

  // Create endpoints for new_upstream
  CASE_EXPECT_TRUE(node1.mutable_endpoint(new_up_disc));
  CASE_EXPECT_TRUE(new_upstream.mutable_endpoint(node1_disc2));
  CASE_EXPECT_TRUE(new_upstream.mutable_endpoint(node3_disc2));
  CASE_EXPECT_TRUE(node3.mutable_endpoint(new_up_disc));

  // Update connector topologies: node3 now proxied through 0x104
  auto n1_connector = node1.get_atbus_connector();
  if (n1_connector) {
    n1_connector->update_topology_peer(new_upstream.get_app_id(), 0, nullptr);
    n1_connector->update_topology_peer(node3.get_app_id(), new_upstream.get_app_id(), nullptr);
  }
  auto n3_connector = node3.get_atbus_connector();
  if (n3_connector) {
    n3_connector->update_topology_peer(new_upstream.get_app_id(), 0, nullptr);
    n3_connector->update_topology_peer(node1.get_app_id(), new_upstream.get_app_id(), nullptr);
  }
  auto nu_connector = new_upstream.get_atbus_connector();
  if (nu_connector) {
    nu_connector->update_topology_peer(node1.get_app_id(), new_upstream.get_app_id(), nullptr);
    nu_connector->update_topology_peer(node3.get_app_id(), new_upstream.get_app_id(), nullptr);
  }

  // Wait for node3 handle to be ready on node1
  pump_phase2([&]() {
    auto *ep = node1.get_endpoint(node3.get_app_id());
    return ep != nullptr && ep->get_ready_connection_handle() != nullptr;
  });

  // Verify proxy changed to new_upstream(0x104)
  if (n1_connector) {
    CASE_EXPECT_EQ(new_upstream.get_app_id(), atapp::test_access::proxy_bus_id(n1_connector, node3.get_app_id()));
  }

  // Send second message: relayed by new_upstream(0x104), direct_source_id = 0x104
  char msg_data2[] = "after-upstream-switch-A8";
  gsl::span<const unsigned char> msg_span2{reinterpret_cast<const unsigned char *>(msg_data2),
                                           static_cast<size_t>(strlen(msg_data2))};
  uint64_t seq2 = 801;
  CASE_EXPECT_EQ(0, node1.send_message(node3.get_app_id(), 100, msg_span2, &seq2));

  pump_phase2([&]() { return g_upstream_test_ctx.received_message_count >= 2; });
  CASE_EXPECT_EQ(2, g_upstream_test_ctx.received_message_count);

  if (g_upstream_test_ctx.received_messages.size() >= 2) {
    CASE_EXPECT_EQ("before-upstream-switch-A8", g_upstream_test_ctx.received_messages[0]);
    CASE_EXPECT_EQ("after-upstream-switch-A8", g_upstream_test_ctx.received_messages[1]);
  }

  // Verify the two messages arrived from different upstream relays
  // First: relayed by old upstream(0x102), direct_source_id = 0x102
  // Second: relayed by new_upstream(0x104), direct_source_id = 0x104
  if (g_upstream_test_ctx.received_direct_source_ids.size() >= 2) {
    CASE_EXPECT_EQ(old_upstream_id, g_upstream_test_ctx.received_direct_source_ids[0]);
    CASE_EXPECT_EQ(new_upstream.get_app_id(), g_upstream_test_ctx.received_direct_source_ids[1]);
    CASE_EXPECT_NE(g_upstream_test_ctx.received_direct_source_ids[0],
                   g_upstream_test_ctx.received_direct_source_ids[1]);
  }
#endif
}
