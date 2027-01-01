// Copyright 2026 atframework
// Test B: Direct connection data send tests
//
// Topology: node1(0x201) --proxy--> upstream(0x203) <--proxy-- node2(0x202)
// allow_direct_connection: true, node1 and node2 are kSameUpstreamPeer
// node1 sends messages to node2 via direct connection (not upstream relay)

#include <atbus_connection.h>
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
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "./atapp_test_access.h"
#include "frame/test_macros.h"

namespace {

struct direct_test_context {
  int received_message_count = 0;
  int forward_response_count = 0;
  int32_t last_forward_response_error = 0;
  std::vector<std::string> received_messages;
  std::vector<atframework::atapp::app_id_t> received_direct_source_ids;
};

static direct_test_context g_direct_test_ctx;

static void reset_direct_test_context() {
  g_direct_test_ctx.received_message_count = 0;
  g_direct_test_ctx.forward_response_count = 0;
  g_direct_test_ctx.last_forward_response_error = 0;
  g_direct_test_ctx.received_messages.clear();
  g_direct_test_ctx.received_direct_source_ids.clear();
}

static std::string get_direct_test_conf_path(const char *filename) {
  std::string conf_path_base;
  atfw::util::file_system::dirname(__FILE__, 0, conf_path_base);
  return conf_path_base + "/" + filename;
}

static bool check_direct_and_skip_if_missing(const std::string &path) {
  if (!atfw::util::file_system::is_exist(path.c_str())) {
    CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << path << " not found, skip this test" << '\n';
    return true;
  }
  return false;
}

// Removes a case-owned temporary configure file on all exit paths
struct temp_conf_file_guard {
  std::string path;
  ~temp_conf_file_guard() {
    if (!path.empty()) {
      atfw::util::file_system::remove(path.c_str());
    }
  }
};

struct direct_three_node_apps {
  atframework::atapp::app node1;
  atframework::atapp::app node2;
  atframework::atapp::app upstream;

  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> node1_discovery;
  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> node2_discovery;
  atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> upstream_discovery;

  bool init_all(const std::string &conf1_override = std::string()) {
    std::string conf1 = conf1_override.empty() ? get_direct_test_conf_path("atapp_test_direct_1.yaml") : conf1_override;
    std::string conf2 = get_direct_test_conf_path("atapp_test_direct_2.yaml");
    std::string conf3 = get_direct_test_conf_path("atapp_test_direct_3.yaml");

    if (check_direct_and_skip_if_missing(conf1)) return false;
    if (check_direct_and_skip_if_missing(conf2)) return false;
    if (check_direct_and_skip_if_missing(conf3)) return false;

    // Init upstream first (it needs to be listening before children connect)
    const char *args_up[] = {"upstream", "-c", conf3.c_str(), "start"};
    if (upstream.init(nullptr, 4, args_up, nullptr) != 0) {
      CASE_MSG_INFO() << CASE_MSG_FCOLOR(RED) << "Failed to init upstream app" << '\n';
      return false;
    }

    const char *args1[] = {"node1", "-c", conf1.c_str(), "start"};
    if (node1.init(nullptr, 4, args1, nullptr) != 0) {
      CASE_MSG_INFO() << CASE_MSG_FCOLOR(RED) << "Failed to init node1 app" << '\n';
      return false;
    }

    const char *args2[] = {"node2", "-c", conf2.c_str(), "start"};
    if (node2.init(nullptr, 4, args2, nullptr) != 0) {
      CASE_MSG_INFO() << CASE_MSG_FCOLOR(RED) << "Failed to init node2 app" << '\n';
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
      node2.run_noblock();
      CASE_THREAD_SLEEP_MS(1);
      atfw::util::time::time_utility::update();
    }
  }

  void wait_for_upstream_connections() {
    pump_until(
        [this]() {
          auto bus1 = node1.get_bus_node();
          auto bus2 = node2.get_bus_node();
          return bus1 && bus1->get_upstream_endpoint() != nullptr && bus2 && bus2->get_upstream_endpoint() != nullptr;
        },
        std::chrono::seconds(8));
  }

  void inject_all_discovery() {
    node1_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    node2_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    upstream_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();

    {
      atapp::protocol::atapp_discovery info;
      node1.pack(info);
      node1_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }
    {
      atapp::protocol::atapp_discovery info;
      node2.pack(info);
      node2_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }
    {
      atapp::protocol::atapp_discovery info;
      upstream.pack(info);
      upstream_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }

    // All nodes know about all other nodes
    auto &node1_gd = node1.get_service_discovery_module()->get_global_discovery();
    auto &node2_gd = node2.get_service_discovery_module()->get_global_discovery();
    auto &upstream_gd = upstream.get_service_discovery_module()->get_global_discovery();

    node1_gd.add_node(node1_discovery);
    node1_gd.add_node(node2_discovery);
    node1_gd.add_node(upstream_discovery);

    node2_gd.add_node(node1_discovery);
    node2_gd.add_node(node2_discovery);
    node2_gd.add_node(upstream_discovery);

    upstream_gd.add_node(node1_discovery);
    upstream_gd.add_node(node2_discovery);
    upstream_gd.add_node(upstream_discovery);
  }

  void inject_discovery_without_node2() {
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
    auto &node2_gd = node2.get_service_discovery_module()->get_global_discovery();
    auto &upstream_gd = upstream.get_service_discovery_module()->get_global_discovery();

    node1_gd.add_node(node1_discovery);
    node1_gd.add_node(upstream_discovery);

    node2_gd.add_node(upstream_discovery);

    upstream_gd.add_node(node1_discovery);
    upstream_gd.add_node(upstream_discovery);
  }

  void inject_node2_discovery_later() {
    node2_discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    {
      atapp::protocol::atapp_discovery info;
      node2.pack(info);
      node2_discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    }

    auto &node1_gd = node1.get_service_discovery_module()->get_global_discovery();
    auto &node2_gd = node2.get_service_discovery_module()->get_global_discovery();
    auto &upstream_gd = upstream.get_service_discovery_module()->get_global_discovery();

    node1_gd.add_node(node2_discovery);
    node2_gd.add_node(node1_discovery);
    node2_gd.add_node(node2_discovery);
    upstream_gd.add_node(node2_discovery);
  }

  void setup_topology() { atapp::test_access::put_siblings(upstream, node1, node2); }

  void create_endpoints() {
    CASE_EXPECT_TRUE(node1.mutable_endpoint(node2_discovery));
    CASE_EXPECT_TRUE(node1.mutable_endpoint(upstream_discovery));
    CASE_EXPECT_TRUE(node2.mutable_endpoint(node1_discovery));
    CASE_EXPECT_TRUE(node2.mutable_endpoint(upstream_discovery));
    CASE_EXPECT_TRUE(upstream.mutable_endpoint(node1_discovery));
    CASE_EXPECT_TRUE(upstream.mutable_endpoint(node2_discovery));
  }

  void pump_until_direct_connected(std::chrono::seconds timeout = std::chrono::seconds(8)) {
    pump_until(
        [this]() {
          auto *ep_on_node1 = node1.get_endpoint(node2.get_app_id());
          auto *ep_on_node2 = node2.get_endpoint(node1.get_app_id());
          return ep_on_node1 != nullptr && ep_on_node1->get_ready_connection_handle() != nullptr &&
                 ep_on_node2 != nullptr && ep_on_node2->get_ready_connection_handle() != nullptr;
        },
        timeout);
  }

  void full_setup_and_connect() {
    wait_for_upstream_connections();
    inject_all_discovery();
    setup_topology();
    create_endpoints();
    pump_until_direct_connected();
  }
};

#if !defined(NDEBUG)
// Leave node2 without an application endpoint for node1. A reverse dial would hide a missed retry on node1.
static bool prepare_one_way_peers(direct_three_node_apps &apps) {
  if (!apps.init_all()) return false;
  auto bus1 = apps.node1.get_bus_node();
  auto bus2 = apps.node2.get_bus_node();
  if (!bus1 || !bus2 || !apps.node1.get_atbus_connector()) return false;
  const auto upstream_id = apps.upstream.get_app_id();
  auto connected = [&]() {
    return bus1->is_endpoint_available(upstream_id) && bus2->is_endpoint_available(upstream_id) &&
           bus1->get_connection_timer_size() == 0 && bus2->get_connection_timer_size() == 0;
  };
  apps.pump_until(connected);
  if (!connected()) return false;
  apps.inject_all_discovery();
  apps.setup_topology();
  const auto id = apps.node2.get_app_id();
  return bus1->get_endpoint(id) == nullptr &&
         bus1->get_topology_relation(id, nullptr) == atbus::topology_relation_type::kSameUpstreamPeer;
}

// Route node1 -> node2 (same-upstream peer dialed by node1) -> synthetic target 0x204.
// Because 0x204 exposes only a simplex address, node1 opens a passive direct peer connection to node2.
static atapp::atapp_endpoint::ptr_t prepare_peer_proxy_target(direct_three_node_apps &apps) {
  if (!prepare_one_way_peers(apps)) return nullptr;
  auto bus1 = apps.node1.get_bus_node();
  auto connector = apps.node1.get_atbus_connector();
  const auto proxy_id = apps.node2.get_app_id();
  if (bus1 == nullptr || connector == nullptr || bus1->get_topology_registry() == nullptr) return nullptr;

  atapp::protocol::atapp_discovery info;
  info.set_id(0x204);
  info.set_name("direct-test-peer-proxy-target");
  info.add_listen("shm://0x204");
  auto discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  apps.node1.get_service_discovery_module()->get_global_discovery().add_node(discovery);
  atapp::test_access::put_topology_peer(apps.node1, info.id(), proxy_id);

  auto target = apps.node1.mutable_endpoint(discovery);
  apps.pump_until([&]() {
    return bus1->is_endpoint_available(proxy_id) && target != nullptr &&
           target->get_ready_connection_handle() != nullptr;
  });
  CASE_EXPECT_TRUE(apps.node1.get_endpoint(proxy_id) == nullptr);
  CASE_EXPECT_EQ(proxy_id, atapp::test_access::proxy_bus_id(connector, info.id()));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, proxy_id).proxy_for_count);
  CASE_EXPECT_TRUE(bus1->is_endpoint_available(proxy_id));
  CASE_EXPECT_TRUE(target != nullptr && target->get_ready_connection_handle() != nullptr);
  return target;
}

// Only the far end is synthetic. The next hop is either node2 (a physical child of upstream)
// or upstream (the actual parent of node1), and has no application handle of its own.
static atapp::atapp_endpoint::ptr_t prepare_transitive_target(direct_three_node_apps &apps, bool via_upstream) {
  if (!prepare_one_way_peers(apps)) return nullptr;
  auto &source = via_upstream ? apps.node1 : apps.upstream;
  const auto proxy_id = via_upstream ? apps.upstream.get_app_id() : apps.node2.get_app_id();
  auto bus = source.get_bus_node();
  auto connector = source.get_atbus_connector();
  if (bus == nullptr || connector == nullptr || bus->get_topology_registry() == nullptr) return nullptr;
  apps.pump_until([&]() { return bus->is_endpoint_available(proxy_id); });
  if (!bus->is_endpoint_available(proxy_id)) return nullptr;

  atapp::protocol::atapp_discovery info;
  info.set_id(0x204);
  info.set_name("direct-test-transitive-target");
  info.add_listen("ipv4://127.0.0.1:21704");
  auto discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  source.get_service_discovery_module()->get_global_discovery().add_node(discovery);
  const auto child = via_upstream ? proxy_id : info.id();
  const auto parent = via_upstream ? info.id() : proxy_id;
  if (via_upstream) {
    // Naming the remote ancestor as a parent alone only creates a placeholder.
    atapp::test_access::put_topology_peer(source, parent, 0);
  }
  atapp::test_access::put_topology_peer(source, child, parent);
  auto target = source.mutable_endpoint(discovery);
  CASE_EXPECT_TRUE(source.get_endpoint(proxy_id) == nullptr);
  CASE_EXPECT_EQ(proxy_id, atapp::test_access::proxy_bus_id(connector, info.id()));
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, proxy_id).proxy_for_count);
  CASE_EXPECT_TRUE(target != nullptr && target->get_ready_connection_handle() != nullptr);
  return target;
}

static void expect_pending_delivery_after_retry(direct_three_node_apps &apps, atapp::atapp_endpoint &endpoint,
                                                bool advance_while_idle) {
  const auto id = apps.node2.get_app_id();
  auto connector = apps.node1.get_atbus_connector();
  auto before = atapp::test_access::handle_info(connector, id);
  CASE_EXPECT_TRUE(before.exists);
  CASE_EXPECT_EQ(0u, before.reconnect_retry_times);
  CASE_EXPECT_TRUE(before.reconnect_next_timepoint <= atapp::app::get_sys_now());
  if (advance_while_idle) {
    atapp::test_access::set_sys_now(atapp::app::get_sys_now() + std::chrono::seconds(2));
    apps.node1.tick();
    CASE_EXPECT_EQ(0u, apps.node1.get_bus_node()->get_connection_timer_size());
    CASE_EXPECT_EQ(before.attempts, atapp::test_access::handle_info(connector, id).attempts);
  }
  int received = 0;
  auto restore = gsl::finally([&]() {
    apps.node2.set_evt_on_forward_request(nullptr);
    if (advance_while_idle) {
      atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
    }
  });
  apps.node2.set_evt_on_forward_request(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg) {
        ++received;
        // An upstream relay can deliver the same payload even if the direct link never recovers.
        CASE_EXPECT_EQ(apps.node1.get_app_id(), sender.direct_source_id);
        CASE_EXPECT_EQ("pending-retry", std::string(reinterpret_cast<const char *>(msg.data.data()), msg.data.size()));
        return 0;
      });
  const unsigned char payload[] = "pending-retry";
  CASE_EXPECT_EQ(0, apps.node1.send_message(id, 100, gsl::span<const unsigned char>(payload, sizeof(payload) - 1)));
  CASE_EXPECT_EQ(1u, endpoint.get_pending_message_count());
  CASE_EXPECT_EQ(0, received);

  CASE_EXPECT_EQ(1u, atapp::test_access::retry_times(connector, id));
  CASE_EXPECT_EQ(before.attempts + 1, atapp::test_access::handle_info(connector, id).attempts);
  CASE_EXPECT_EQ(1u, apps.node1.get_bus_node()->get_connection_timer_size());
  apps.pump_until([&]() { return received > 0; });
  CASE_EXPECT_TRUE(apps.node1.get_bus_node()->is_endpoint_available(id));
  CASE_EXPECT_TRUE(endpoint.get_ready_connection_handle() != nullptr);
  CASE_EXPECT_EQ(1, received);
  CASE_EXPECT_EQ(0u, endpoint.get_pending_message_count());
  auto after = atapp::test_access::handle_info(connector, id);
  CASE_EXPECT_TRUE(after.exists);
  CASE_EXPECT_EQ(0u, after.proxy_bus_id);
  CASE_EXPECT_EQ(0u, after.reconnect_retry_times);
  CASE_EXPECT_TRUE(after.reconnect_next_timepoint == std::chrono::system_clock::from_time_t(0));
  CASE_EXPECT_TRUE(after.timer_handle.expired());

  const auto resolutions = atapp::test_access::resolutions(connector);
  for (size_t i = 0; i < 128; ++i) {
    CASE_EXPECT_EQ(0, apps.node1.send_message(id, 100, {payload, sizeof(payload) - 1}));
  }
  apps.pump_until([&] { return received >= 129; });
  CASE_EXPECT_EQ(129, received);
  CASE_EXPECT_EQ(resolutions, atapp::test_access::resolutions(connector));
  CASE_EXPECT_EQ(after.attempts, atapp::test_access::handle_info(connector, id).attempts);
}
#endif

}  // namespace

// ============================================================
// B.1: direct_discovery_ready_connect_send
// Discovery already exists, initiate direct connection and send successfully.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_discovery_ready_connect_send) {
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.full_setup_and_connect();

  // Verify direct connection handle exists
  auto *ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(ep_node2 != nullptr);
  if (ep_node2 != nullptr) {
    CASE_EXPECT_TRUE(ep_node2->get_ready_connection_handle() != nullptr);
  }

  // Set up receive callback on node2
  apps.node2.set_evt_on_forward_request([&apps](atframework::atapp::app &,
                                                const atframework::atapp::app::message_sender_t &sender,
                                                const atframework::atapp::app::message_t &msg) {
    CASE_EXPECT_EQ(apps.node1.get_app_id(), sender.id);
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_direct_test_ctx.received_messages.emplace_back(received.data(), received.size());
    g_direct_test_ctx.received_direct_source_ids.push_back(sender.direct_source_id);
    ++g_direct_test_ctx.received_message_count;
    CASE_MSG_INFO() << "B.1: node2 received: " << received << ", direct_source=0x" << std::hex
                    << sender.direct_source_id << std::dec << '\n';
    return 0;
  });

  // Send from node1 to node2
  char msg_data[] = "direct-connect-B1";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 0;
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node2.get_app_id(), 100, msg_span, &seq));

  apps.pump_until([&]() { return g_direct_test_ctx.received_message_count >= 1; });

  CASE_EXPECT_EQ(1, g_direct_test_ctx.received_message_count);
  if (!g_direct_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("direct-connect-B1", g_direct_test_ctx.received_messages[0]);
  }

  // Verify the message arrived via direct connection (direct_source_id = node1's bus id)
  if (!g_direct_test_ctx.received_direct_source_ids.empty()) {
    CASE_EXPECT_EQ(apps.node1.get_app_id(), g_direct_test_ctx.received_direct_source_ids[0]);
  }
}

// ============================================================
// B.2: direct_discovery_missing_wait_then_send
// Endpoint created but direct connection not ready yet -> message goes
// pending -> delivered after the direct connection becomes ready.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_discovery_missing_wait_then_send) {
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.wait_for_upstream_connections();

  // Phase 1: Only inject discovery for node1 and upstream, NOT node2 yet
  apps.inject_discovery_without_node2();

  // Setup partial topology (without node2)
  atapp::test_access::put_parent_child(apps.upstream, apps.node1);
  atapp::test_access::put_topology_peer(apps.node2, apps.upstream.get_app_id(), 0);

  CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(apps.upstream_discovery));
  CASE_EXPECT_TRUE(apps.upstream.mutable_endpoint(apps.node1_discovery));

  // Verify no endpoint for node2 yet on node1
  CASE_EXPECT_TRUE(apps.node1.get_endpoint(apps.node2.get_app_id()) == nullptr);

  // Set up receive callback on node2
  apps.node2.set_evt_on_forward_request([](atframework::atapp::app &,
                                           const atframework::atapp::app::message_sender_t &sender,
                                           const atframework::atapp::app::message_t &msg) {
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_direct_test_ctx.received_messages.emplace_back(received.data(), received.size());
    g_direct_test_ctx.received_direct_source_ids.push_back(sender.direct_source_id);
    ++g_direct_test_ctx.received_message_count;
    CASE_MSG_INFO() << "B.2: node2 received: " << received << ", direct_source=0x" << std::hex
                    << sender.direct_source_id << std::dec << '\n';
    return 0;
  });

  // Phase 2: Node2 discovery arrives — inject and set up topology
  apps.inject_node2_discovery_later();

  apps.setup_topology();

  // Create endpoints for node2 on all nodes
  CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(apps.node2_discovery));
  CASE_EXPECT_TRUE(apps.upstream.mutable_endpoint(apps.node2_discovery));
  CASE_EXPECT_TRUE(apps.node2.mutable_endpoint(apps.node1_discovery));
  CASE_EXPECT_TRUE(apps.node2.mutable_endpoint(apps.upstream_discovery));

  // Endpoint exists but direct connection not ready yet — send should go to pending queue
  auto *ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(ep_node2 != nullptr);
  if (ep_node2 != nullptr) {
    CASE_EXPECT_TRUE(ep_node2->get_ready_connection_handle() == nullptr);
  }

  // Send message — should NOT be delivered immediately, goes to pending queue
  char msg_data[] = "pending-before-connect-B2";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 0;
  apps.node1.send_message(apps.node2.get_app_id(), 100, msg_span, &seq);

  // Right after send: the direct connection is not ready yet (asserted above), so the
  // message must be enqueued into the endpoint pending queue synchronously and must not
  // have been delivered. No event loop has run between send and this check, so this is
  // deterministic regardless of machine load.
  ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(ep_node2 != nullptr);
  CASE_EXPECT_EQ(0, g_direct_test_ctx.received_message_count);
  if (ep_node2 != nullptr) {
    CASE_EXPECT_GT(ep_node2->get_pending_message_count(), static_cast<size_t>(0));
    CASE_MSG_INFO() << "B.2: pending right after send=" << ep_node2->get_pending_message_count() << '\n';
  }

  // Pump event loop a few rounds to ensure the message keeps staying pending while the
  // direct connection is not ready (rules out the false negative that IO events simply
  // haven't been processed yet). On a heavily loaded machine the direct connection may
  // finish during these rounds; in that case the pending message is allowed to be flushed,
  // so break out early and skip the strict "still pending" assertion below.
  bool connected_during_pump = false;
  for (int i = 0; i < 64; ++i) {
    apps.upstream.run_noblock();
    apps.node1.run_noblock();
    apps.node2.run_noblock();

    ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
    bool connection_ready = (ep_node2 != nullptr && ep_node2->get_ready_connection_handle() != nullptr);
    if (connection_ready || g_direct_test_ctx.received_message_count > 0) {
      connected_during_pump = true;
      CASE_MSG_INFO() << "B.2: direct connection became ready during pump at round " << i
                      << ", skip strict pending check" << '\n';
      break;
    }
  }

  // Only assert "still pending" when the direct connection has not completed yet.
  if (!connected_during_pump) {
    // Verify message is still NOT delivered after pumping
    CASE_EXPECT_EQ(0, g_direct_test_ctx.received_message_count);

    // Verify message is in pending queue
    ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
    CASE_EXPECT_TRUE(ep_node2 != nullptr);
    if (ep_node2 != nullptr) {
      CASE_EXPECT_GT(ep_node2->get_pending_message_count(), static_cast<size_t>(0));
      CASE_MSG_INFO() << "B.2: pending after pump=" << ep_node2->get_pending_message_count() << '\n';
    }
  }

  // Wait for direct connection → pending message should be delivered
  apps.pump_until_direct_connected();
  apps.pump_until([&]() { return g_direct_test_ctx.received_message_count >= 1; });

  CASE_EXPECT_EQ(1, g_direct_test_ctx.received_message_count);
  if (!g_direct_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("pending-before-connect-B2", g_direct_test_ctx.received_messages[0]);
  }
  // Verify data arrived via direct connection
  if (!g_direct_test_ctx.received_direct_source_ids.empty()) {
    CASE_EXPECT_EQ(apps.node1.get_app_id(), g_direct_test_ctx.received_direct_source_ids[0]);
  }
}

// ============================================================
// B.3: direct_connected_send_success
// Already directly connected, send message succeeds immediately.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_connected_send_success) {
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.full_setup_and_connect();

  // Set up receive callback on node2
  apps.node2.set_evt_on_forward_request([&apps](atframework::atapp::app &,
                                                const atframework::atapp::app::message_sender_t &sender,
                                                const atframework::atapp::app::message_t &msg) {
    CASE_EXPECT_EQ(apps.node1.get_app_id(), sender.id);
    CASE_EXPECT_EQ(200, msg.type);
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_direct_test_ctx.received_messages.emplace_back(received.data(), received.size());
    g_direct_test_ctx.received_direct_source_ids.push_back(sender.direct_source_id);
    ++g_direct_test_ctx.received_message_count;
    CASE_MSG_INFO() << "B.3: node2 received: " << received << ", direct_source=0x" << std::hex
                    << sender.direct_source_id << std::dec << '\n';
    return 0;
  });

  // Send multiple messages from node1 to node2
  char msg1[] = "direct-msg1-B3";
  gsl::span<const unsigned char> span1{reinterpret_cast<const unsigned char *>(msg1), strlen(msg1)};
  uint64_t seq = 0;
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node2.get_app_id(), 200, span1, &seq));

  char msg2[] = "direct-msg2-B3";
  gsl::span<const unsigned char> span2{reinterpret_cast<const unsigned char *>(msg2), strlen(msg2)};
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node2.get_app_id(), 200, span2, &seq));

  apps.pump_until([&]() { return g_direct_test_ctx.received_message_count >= 2; });

  CASE_EXPECT_EQ(2, g_direct_test_ctx.received_message_count);
  if (g_direct_test_ctx.received_messages.size() >= 2) {
    CASE_EXPECT_EQ("direct-msg1-B3", g_direct_test_ctx.received_messages[0]);
    CASE_EXPECT_EQ("direct-msg2-B3", g_direct_test_ctx.received_messages[1]);
  }

  // Verify all messages arrived via direct connection (not upstream relay)
  for (const auto &src_id : g_direct_test_ctx.received_direct_source_ids) {
    CASE_EXPECT_EQ(apps.node1.get_app_id(), src_id);
  }

  // Also test reverse direction: node2 → node1
  int node1_received = 0;
  apps.node1.set_evt_on_forward_request(
      [&node1_received, &apps](atframework::atapp::app &, const atframework::atapp::app::message_sender_t &sender,
                               const atframework::atapp::app::message_t &) {
        CASE_EXPECT_EQ(apps.node2.get_app_id(), sender.id);
        ++node1_received;
        return 0;
      });

  char msg3[] = "reverse-B3";
  gsl::span<const unsigned char> span3{reinterpret_cast<const unsigned char *>(msg3), strlen(msg3)};
  CASE_EXPECT_EQ(0, apps.node2.send_message(apps.node1.get_app_id(), 201, span3, &seq));

  apps.pump_until([&]() { return node1_received >= 1; });
  CASE_EXPECT_EQ(1, node1_received);
}

// ============================================================
// B.4: direct_reconnect_success_after_failure
// Direct connection goes unready → messages pending → reconnect →
// pending messages delivered → new messages also succeed.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_reconnect_success_after_failure) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "test_access::set_unready() only available in Debug builds, skip"
                  << '\n';
  return;
#else
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.full_setup_and_connect();

  // Set up receive callback on node2
  apps.node2.set_evt_on_forward_request([](atframework::atapp::app &,
                                           const atframework::atapp::app::message_sender_t &sender,
                                           const atframework::atapp::app::message_t &msg) {
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_direct_test_ctx.received_messages.emplace_back(received.data(), received.size());
    g_direct_test_ctx.received_direct_source_ids.push_back(sender.direct_source_id);
    ++g_direct_test_ctx.received_message_count;
    CASE_MSG_INFO() << "B.4: node2 received: " << received << ", direct_source=0x" << std::hex
                    << sender.direct_source_id << std::dec << '\n';
    return 0;
  });

  // First message: verify normal send works
  char msg1[] = "before-disconnect-B4";
  gsl::span<const unsigned char> span1{reinterpret_cast<const unsigned char *>(msg1), strlen(msg1)};
  uint64_t seq = 0;
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node2.get_app_id(), 100, span1, &seq));

  apps.pump_until([&]() { return g_direct_test_ctx.received_message_count >= 1; });
  CASE_EXPECT_EQ(1, g_direct_test_ctx.received_message_count);

  // Simulate disconnect by setting the handle to unready
  auto n1_connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_connector != nullptr);
  if (n1_connector) {
    CASE_MSG_INFO() << "B.4: Setting handle unready to simulate disconnect..." << '\n';
    atapp::test_access::set_unready(n1_connector, apps.node2.get_app_id());
  }

  // Send while unready — should go to pending queue
  char msg2[] = "during-reconnect-B4";
  gsl::span<const unsigned char> span2{reinterpret_cast<const unsigned char *>(msg2), strlen(msg2)};
  apps.node1.send_message(apps.node2.get_app_id(), 100, span2, &seq);

  auto *ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(ep_node2 != nullptr);
  if (ep_node2 != nullptr) {
    CASE_EXPECT_GT(ep_node2->get_pending_message_count(), static_cast<size_t>(0));
  }

  // Simulate reconnect
  if (n1_connector) {
    CASE_MSG_INFO() << "B.4: Setting handle ready to simulate reconnect..." << '\n';
    atapp::test_access::set_ready(n1_connector, apps.node2.get_app_id());
  }

  // Pump to let pending messages be delivered
  apps.pump_until([&]() { return g_direct_test_ctx.received_message_count >= 2; });
  CASE_EXPECT_GE(g_direct_test_ctx.received_message_count, 2);

  // Third message: after reconnection, should send directly
  char msg3[] = "after-reconnect-B4";
  gsl::span<const unsigned char> span3{reinterpret_cast<const unsigned char *>(msg3), strlen(msg3)};
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node2.get_app_id(), 100, span3, &seq));

  ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
  if (ep_node2 != nullptr) {
    CASE_EXPECT_EQ(static_cast<size_t>(0), ep_node2->get_pending_message_count());
  }

  apps.pump_until([&]() { return g_direct_test_ctx.received_message_count >= 3; });
  CASE_EXPECT_EQ(3, g_direct_test_ctx.received_message_count);

  // Verify all messages content
  if (g_direct_test_ctx.received_messages.size() >= 3) {
    CASE_EXPECT_EQ("before-disconnect-B4", g_direct_test_ctx.received_messages[0]);
    CASE_EXPECT_EQ("during-reconnect-B4", g_direct_test_ctx.received_messages[1]);
    CASE_EXPECT_EQ("after-reconnect-B4", g_direct_test_ctx.received_messages[2]);
  }

  // Verify all messages arrived via direct connection
  for (const auto &src_id : g_direct_test_ctx.received_direct_source_ids) {
    CASE_EXPECT_EQ(apps.node1.get_app_id(), src_id);
  }
#endif
}

#if !defined(NDEBUG)
CASE_TEST(atapp_direct_connect, idle_proxy_disconnect_preserves_reentrant_replacement) {
  direct_three_node_apps apps;
  auto target = prepare_peer_proxy_target(apps);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) return;

  auto bus = apps.node1.get_bus_node();
  auto connector = apps.node1.get_atbus_connector();
  const auto proxy_id = apps.node2.get_app_id();
  int disconnected = 0;
  atapp::atapp_endpoint::ptr_t replacement;
  auto restore = gsl::finally([&]() { apps.node1.set_evt_on_app_disconnected(nullptr); });
  apps.node1.set_evt_on_app_disconnected([&](atapp::app &source, atbus::endpoint &peer, int result) {
    if (peer.get_id() != proxy_id) return 0;
    ++disconnected;
    CASE_EXPECT_EQ(0, result);
    CASE_EXPECT_TRUE(bus->get_endpoint(proxy_id) == nullptr);
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, proxy_id));
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target->get_id()));
    // Re-enter from the deferred disconnect, after the old proxy has been detached.
    replacement = source.mutable_endpoint(apps.node2_discovery);
    return 0;
  });

  apps.node1.remove_endpoint(target->get_id());
  CASE_EXPECT_EQ(0, disconnected);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(proxy_id));
  const auto idle = atapp::test_access::handle_info(connector, proxy_id);
  CASE_EXPECT_TRUE(idle.pending_timer_timeout > atapp::app::get_sys_now());
  atapp::test_access::set_sys_now(idle.pending_timer_timeout + std::chrono::milliseconds(1));
  apps.node1.tick();
  CASE_EXPECT_EQ(1, disconnected);
  CASE_EXPECT_FALSE(target->has_connection_handle());
  CASE_EXPECT_TRUE(bus->get_endpoint(proxy_id) == nullptr);
  CASE_EXPECT_TRUE(replacement != nullptr && replacement->has_connection_handle());
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, proxy_id));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, proxy_id).proxy_for_count);
  apps.node1.set_evt_on_app_disconnected(nullptr);
  apps.node1.remove_endpoint(proxy_id);
  // A reentrant dial keeps only its physical cooldown until the handshake has finished.
  const auto state = atapp::test_access::handle_info(connector, proxy_id);
  CASE_EXPECT_TRUE(state.exists && !state.active);
  CASE_EXPECT_EQ(1u, state.attempts);
  apps.pump_until([&] { return bus->get_connection_timer_size() == 0; });
  atapp::test_access::set_sys_now(state.reconnect_next_timepoint);
  apps.node1.tick();
  atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, proxy_id));
  CASE_EXPECT_EQ(1, disconnected);
}

CASE_TEST(atapp_direct_connect, idle_proxy_reused_before_disconnect) {
  using access = atapp::test_access;
  direct_three_node_apps apps;
  auto restore = gsl::finally([] { access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  auto target = prepare_peer_proxy_target(apps);
  CASE_EXPECT_TRUE(target != nullptr);
  if (!target) {
    return;
  }
  auto bus = apps.node1.get_bus_node();
  const auto id = apps.node2.get_app_id();
  auto co = apps.node1.get_atbus_connector();
  auto original = bus->get_endpoint(id)->watch();
  auto discovery = target->get_discovery();
  const auto attempts = access::handle_info(co, id).attempts;
  apps.node1.remove_endpoint(target->get_id());
  const auto idle = access::handle_info(co, id);
  CASE_EXPECT_TRUE(idle.pending_timer_timeout > atapp::app::get_sys_now());
  auto replacement = apps.node1.mutable_endpoint(discovery);
  CASE_EXPECT_TRUE(replacement != nullptr && replacement->get_ready_connection_handle() != nullptr);
  CASE_EXPECT_TRUE(access::handle_info(co, id).timer_handle.expired());
  access::set_sys_now(idle.pending_timer_timeout + std::chrono::milliseconds(1));
  apps.node1.tick();
  CASE_EXPECT_TRUE(bus->get_endpoint(id) == original.get() && bus->is_endpoint_available(id));
  CASE_EXPECT_EQ(attempts, access::handle_info(co, id).attempts);
  CASE_EXPECT_EQ(1u, access::handle_info(co, id).proxy_for_count);
}

CASE_TEST(atapp_direct_connect, idle_proxy_disconnect_ignores_replaced_connection) {
  using access = atapp::test_access;
  direct_three_node_apps apps;
  auto restore = gsl::finally([] { access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  auto target = prepare_peer_proxy_target(apps);
  CASE_EXPECT_TRUE(target != nullptr);
  if (!target) {
    return;
  }
  auto bus = apps.node1.get_bus_node();
  auto remote = apps.node2.get_bus_node();
  auto co = apps.node1.get_atbus_connector();
  const auto id = apps.node2.get_app_id();
  auto original = bus->get_endpoint(id)->watch();
  apps.node1.remove_endpoint(target->get_id());
  const auto idle = access::handle_info(co, id);
  CASE_EXPECT_TRUE(idle.pending_timer_timeout > atapp::app::get_sys_now());

  // The remote replaces its connection before the idle timer fires, without creating a new business handle.
  CASE_EXPECT_EQ(0, remote->disconnect(apps.node1.get_app_id()));
  apps.pump_until([&] { return bus->get_endpoint(id) == nullptr; });
  CASE_EXPECT_TRUE(bus->get_endpoint(id) == nullptr);
  CASE_EXPECT_EQ(0, remote->connect(apps.node1.get_origin_configure().bus().listen(0)));
  apps.pump_until([&] { return bus->is_endpoint_available(id); });
  auto *replacement = bus->get_endpoint(id);
  CASE_EXPECT_TRUE(replacement != nullptr && replacement != original.get());
  CASE_EXPECT_TRUE(atapp::app::get_sys_now() < idle.pending_timer_timeout);
  access::set_sys_now(idle.pending_timer_timeout + std::chrono::milliseconds(1));
  apps.node1.tick();
  CASE_EXPECT_FALSE(access::has_handle(co, id));
  CASE_EXPECT_TRUE(bus->get_endpoint(id) == replacement && bus->is_endpoint_available(id));
}

CASE_TEST(atapp_direct_connect, promoted_proxy_stays_connected_after_last_target) {
  direct_three_node_apps apps;
  auto target = prepare_peer_proxy_target(apps);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) return;

  auto proxy = apps.node1.mutable_endpoint(apps.node2_discovery);
  CASE_EXPECT_TRUE(proxy != nullptr);
  if (proxy == nullptr) return;
  const auto proxy_id = apps.node2.get_app_id();
  auto connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(proxy->get_ready_connection_handle() != nullptr);
  CASE_EXPECT_EQ(0u, proxy->get_pending_message_count());
  apps.node1.remove_endpoint(target->get_id());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target->get_id()));
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, proxy_id).proxy_for_count);
  CASE_EXPECT_TRUE(atapp::test_access::is_ready(connector, proxy_id));
  CASE_EXPECT_TRUE(proxy->get_ready_connection_handle() != nullptr);
  CASE_EXPECT_TRUE(apps.node1.get_bus_node()->is_endpoint_available(proxy_id));
}

CASE_TEST(atapp_direct_connect, expired_proxy_disconnects_and_closes_descendants) {
  direct_three_node_apps apps;
  auto target = prepare_peer_proxy_target(apps);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) return;

  const auto proxy_id = apps.node2.get_app_id();
  auto connector = apps.node1.get_atbus_connector();
  int disconnected = 0;
  auto restore = gsl::finally([&]() {
    apps.node1.set_evt_on_app_disconnected(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  apps.node1.set_evt_on_app_disconnected([&](atapp::app &, atbus::endpoint &peer, int) {
    if (peer.get_id() == proxy_id) ++disconnected;
    return 0;
  });
  atapp::test_access::delete_topology_peer(apps.node1, proxy_id);
  const auto lost = atapp::test_access::handle_info(connector, proxy_id);
  CASE_EXPECT_TRUE(lost.lost_topology_timeout > atapp::app::get_sys_now());
  if (lost.lost_topology_timeout <= atapp::app::get_sys_now()) return;
  atapp::test_access::set_sys_now(lost.lost_topology_timeout);
  apps.node1.tick();
  CASE_EXPECT_EQ(0, disconnected);
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, target->get_id()).dirty);
  CASE_EXPECT_TRUE(target->get_ready_connection_handle() == nullptr);
  const auto idle = atapp::test_access::handle_info(connector, proxy_id);
  CASE_EXPECT_EQ(0u, idle.proxy_for_count);
  CASE_EXPECT_TRUE(idle.pending_timer_timeout > lost.lost_topology_timeout);
  atapp::test_access::set_sys_now(idle.pending_timer_timeout + std::chrono::milliseconds(1));
  apps.node1.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, proxy_id));
  atapp::test_access::set_sys_now(target->get_gc_timepoint());
  apps.node1.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target->get_id()));
  CASE_EXPECT_FALSE(target->has_connection_handle());
  CASE_EXPECT_TRUE(apps.node1.get_bus_node()->get_endpoint(proxy_id) == nullptr);
  CASE_EXPECT_EQ(1, disconnected);
}

CASE_TEST(atapp_direct_connect, expired_target_closes_handle_before_idle_proxy_disconnect_callback) {
  direct_three_node_apps apps;
  auto target = prepare_peer_proxy_target(apps);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) return;

  const auto proxy_id = apps.node2.get_app_id();
  const auto target_id = target->get_id();
  auto connector = apps.node1.get_atbus_connector();
  int disconnected = 0;
  auto restore = gsl::finally([&]() {
    apps.node1.set_evt_on_app_disconnected(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  apps.node1.set_evt_on_app_disconnected([&](atapp::app &source, atbus::endpoint &peer, int) {
    if (peer.get_id() != proxy_id) return 0;
    ++disconnected;
    // Target's old app_handle must already be closed and unbound before disconnect callbacks run.
    CASE_EXPECT_FALSE(target->has_connection_handle());
    CASE_EXPECT_TRUE(target->get_ready_connection_handle() == nullptr);
    auto rebuilt = source.mutable_endpoint(target->get_discovery());
    CASE_EXPECT_EQ(target.get(), rebuilt.get());
    CASE_EXPECT_TRUE(target->has_connection_handle());
    return 0;
  });

  apps.node1.tick();
  atapp::test_access::delete_topology_peer(apps.node1, target_id);
  const auto lost = atapp::test_access::handle_info(connector, target_id);
  CASE_EXPECT_TRUE(lost.lost_topology_timeout > atapp::app::get_sys_now());
  if (lost.lost_topology_timeout <= atapp::app::get_sys_now()) return;
  atapp::test_access::set_sys_now(lost.lost_topology_timeout);
  apps.node1.tick();
  CASE_EXPECT_EQ(0, disconnected);
  CASE_EXPECT_FALSE(target->has_connection_handle());
  const auto idle = atapp::test_access::handle_info(connector, proxy_id);
  CASE_EXPECT_TRUE(idle.pending_timer_timeout > lost.lost_topology_timeout);
  atapp::test_access::set_sys_now(idle.pending_timer_timeout + std::chrono::milliseconds(1));
  apps.node1.tick();
  CASE_EXPECT_EQ(1, disconnected);
  CASE_EXPECT_TRUE(target->has_connection_handle());
  CASE_EXPECT_TRUE(atapp::test_access::has_handle(connector, target_id));
}

CASE_TEST(atapp_direct_connect, direct_downstream_proxy_stays_connected_after_last_target) {
  direct_three_node_apps apps;
  auto target = prepare_transitive_target(apps, /*via_upstream=*/false);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) return;

  auto bus = apps.upstream.get_bus_node();
  auto connector = apps.upstream.get_atbus_connector();
  const auto child_id = apps.node2.get_app_id();
  const auto target_id = target->get_id();
  auto target_discovery = target->get_discovery();
  int disconnected = 0;
  auto restore = gsl::finally([&]() {
    apps.upstream.set_evt_on_app_disconnected(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  apps.upstream.set_evt_on_app_disconnected([&](atapp::app &, atbus::endpoint &peer, int) {
    if (peer.get_id() == child_id) ++disconnected;
    return 0;
  });

  // Removing the last target releases the idle connector record without disconnecting the physical child.
  apps.upstream.remove_endpoint(target_id);
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target_id));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, child_id));
  CASE_EXPECT_EQ(0, disconnected);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(child_id));

  // Even when the child's topology is deleted and expires, the physical child link must remain connected.
  target = apps.upstream.mutable_endpoint(target_discovery);
  CASE_EXPECT_TRUE(target != nullptr && target->get_ready_connection_handle() != nullptr);
  if (!target) return;
  apps.upstream.tick();
  atapp::test_access::delete_topology_peer(apps.upstream, child_id);
  const auto lost = atapp::test_access::handle_info(connector, child_id);
  CASE_EXPECT_TRUE(lost.lost_topology_timeout > atapp::app::get_sys_now());
  if (lost.lost_topology_timeout <= atapp::app::get_sys_now()) return;
  atapp::test_access::set_sys_now(lost.lost_topology_timeout);
  apps.upstream.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, child_id));
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, target->get_id()).dirty);
  CASE_EXPECT_TRUE(target->get_ready_connection_handle() == nullptr);
  atapp::test_access::set_sys_now(target->get_gc_timepoint());
  apps.upstream.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target_id));
  CASE_EXPECT_FALSE(target->has_connection_handle());
  CASE_EXPECT_EQ(0, disconnected);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(child_id));
}

CASE_TEST(atapp_direct_connect, direct_upstream_stays_connected_after_last_target) {
  direct_three_node_apps apps;
  auto target = prepare_transitive_target(apps, /*via_upstream=*/true);
  CASE_EXPECT_TRUE(target != nullptr);
  if (target == nullptr) return;

  auto bus = apps.node1.get_bus_node();
  auto connector = apps.node1.get_atbus_connector();
  const auto upstream_id = apps.upstream.get_app_id();
  apps.node1.remove_endpoint(target->get_id());
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, target->get_id()));
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, upstream_id));
  CASE_EXPECT_TRUE(bus->get_upstream_endpoint() != nullptr && bus->get_upstream_endpoint()->get_id() == upstream_id);
  CASE_EXPECT_TRUE(bus->is_endpoint_available(upstream_id));
}

CASE_TEST(atapp_direct_connect, closing_does_not_redial_removed_peer) {
  direct_three_node_apps apps;
  const bool ready = prepare_one_way_peers(apps);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  auto bus = apps.node1.get_bus_node();
  auto endpoint = apps.node1.mutable_endpoint(apps.node2_discovery);
  const auto id = apps.node2.get_app_id();
  auto connected = [&]() {
    return endpoint != nullptr && endpoint->get_ready_connection_handle() != nullptr &&
           bus->is_endpoint_available(id) && bus->get_connection_timer_size() == 0;
  };
  apps.pump_until(connected);
  CASE_EXPECT_TRUE(connected());
  if (!connected()) return;
  CASE_EXPECT_EQ(0, apps.node1.stop());
  CASE_EXPECT_EQ(0, bus->disconnect(id));
  CASE_EXPECT_TRUE(endpoint->get_ready_connection_handle() == nullptr);
  auto after = atapp::test_access::handle_info(apps.node1.get_atbus_connector(), id);
  CASE_EXPECT_EQ(0u, after.reconnect_retry_times);
  CASE_EXPECT_TRUE(after.timer_handle.expired());
  CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
}

CASE_TEST(atapp_direct_connect, reconnect_on_demand_after_discovery_returns) {
  direct_three_node_apps apps;
  const bool ready = prepare_one_way_peers(apps);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  // The caller still has the discovery snapshot, but the connector must wait for the global index to recover.
  auto &discovery = apps.node1.get_service_discovery_module()->get_global_discovery();
  auto connector = apps.node1.get_atbus_connector();
  const auto id = apps.node2.get_app_id();
  discovery.remove_node(apps.node2_discovery);
  auto endpoint = apps.node1.mutable_endpoint(apps.node2_discovery);
  CASE_EXPECT_TRUE(endpoint != nullptr);
  if (!endpoint) return;
  auto waiting = atapp::test_access::handle_info(connector, id);
  CASE_EXPECT_EQ(0u, waiting.reconnect_retry_times);
  CASE_EXPECT_EQ(0u, waiting.attempts);
  discovery.add_node(apps.node2_discovery);
  connector->on_discovery_event(atapp::etcd_discovery_action_t::kPut, apps.node2_discovery);
  CASE_EXPECT_TRUE(atapp::test_access::handle_info(connector, id).reconnect_next_timepoint ==
                   waiting.reconnect_next_timepoint);
  expect_pending_delivery_after_retry(apps, *endpoint, /*advance_while_idle=*/true);
}

CASE_TEST(atapp_direct_connect, deleted_topology_waits_for_put_before_direct_dial) {
  direct_three_node_apps apps;
  const bool ready = prepare_one_way_peers(apps);
  CASE_EXPECT_TRUE(ready);
  if (!ready) {
    return;
  }
  const auto id = apps.node2.get_app_id();
  auto connector = apps.node1.get_atbus_connector();
  auto bus = apps.node1.get_bus_node();
  auto &registry = apps.node1.get_service_discovery_module()->get_global_discovery();
  registry.remove_node(apps.node2_discovery);
  auto endpoint = apps.node1.mutable_endpoint(apps.node2_discovery);
  CASE_EXPECT_TRUE(endpoint != nullptr);
  if (!endpoint) {
    return;
  }
  atapp::test_access::delete_topology_peer(apps.node1, id);
  registry.add_node(apps.node2_discovery);
  connector->on_discovery_event(atapp::etcd_discovery_action_t::kPut, apps.node2_discovery);
  const unsigned char payload[] = "restore";
  CASE_EXPECT_EQ(0, apps.node1.send_message(id, 111, {payload, sizeof(payload) - 1}));
  CASE_EXPECT_EQ(1u, endpoint->get_pending_message_count());
  CASE_EXPECT_EQ(0u, atapp::test_access::handle_info(connector, id).attempts);
  CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());

  size_t received = 0;
  auto restore = gsl::finally([&] { apps.node2.set_evt_on_forward_request(nullptr); });
  apps.node2.set_evt_on_forward_request(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg) {
        CASE_EXPECT_EQ(apps.node1.get_app_id(), sender.direct_source_id);
        CASE_EXPECT_EQ(111, msg.type);
        ++received;
        return 0;
      });
  atapp::test_access::put_topology_peer(apps.node1, id, apps.upstream.get_app_id());
  CASE_EXPECT_EQ(0u, bus->get_connection_timer_size());
  apps.pump_until([&] { return received != 0; });
  CASE_EXPECT_EQ(1u, received);
  CASE_EXPECT_EQ(1u, atapp::test_access::handle_info(connector, id).attempts);
  CASE_EXPECT_EQ(0u, endpoint->get_pending_message_count());
}

CASE_TEST(atapp_direct_connect, reconnect_after_direct_endpoint_removal) {
  direct_three_node_apps apps;
  const bool ready = prepare_one_way_peers(apps);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  const auto id = apps.node2.get_app_id();
  auto bus = apps.node1.get_bus_node();
  auto remote = apps.node2.get_bus_node();
  auto endpoint = apps.node1.mutable_endpoint(apps.node2_discovery);
  CASE_EXPECT_TRUE(endpoint != nullptr);
  if (!endpoint) return;
  auto established = [&]() {
    return endpoint->get_ready_connection_handle() != nullptr && bus->is_endpoint_available(id) &&
           remote->is_endpoint_available(apps.node1.get_app_id()) && bus->get_connection_timer_size() == 0 &&
           remote->get_connection_timer_size() == 0;
  };
  apps.pump_until(established);
  CASE_EXPECT_TRUE(established());
  if (!established()) return;

  // Close both ends before pumping so the new handshake cannot reuse the old remote endpoint.
  CASE_EXPECT_EQ(0, remote->disconnect(apps.node1.get_app_id()));
  CASE_EXPECT_EQ(0, bus->disconnect(id));
  CASE_EXPECT_TRUE(remote->get_endpoint(apps.node1.get_app_id()) == nullptr);
  CASE_EXPECT_TRUE(bus->get_endpoint(id) == nullptr);
  CASE_EXPECT_TRUE(endpoint->get_ready_connection_handle() == nullptr);
  CASE_EXPECT_FALSE(atapp::test_access::is_ready(apps.node1.get_atbus_connector(), id));
  expect_pending_delivery_after_retry(apps, *endpoint, /*advance_while_idle=*/false);
}

static void check_failed_handshake_retries(bool renew_demand) {
  direct_three_node_apps apps;
  const bool ready = prepare_one_way_peers(apps);
  CASE_EXPECT_TRUE(ready);
  if (!ready) return;

  auto bus1 = apps.node1.get_bus_node();
  auto bus2 = apps.node2.get_bus_node();
  auto connector = apps.node1.get_atbus_connector();
  const auto id = apps.node2.get_app_id();
  uint32_t accepted = 0;
  auto original = bus2->get_on_new_connection_handle();
  auto restore = gsl::finally([&]() {
    bus2->set_on_new_connection_handle(original);
    apps.node2.set_evt_on_forward_request(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  // Count real TCP accepts and close each stream before registration can create an endpoint.
  bus2->set_on_new_connection_handle([&](const atbus::node &node, const atbus::connection *conn) {
    if (conn != nullptr && conn->check_flag(atbus::connection::flag_t::kServerMode) &&
        conn->get_status() == atbus::connection::state_t::kHandshaking) {
      ++accepted;
      auto incoming = conn->watch();
      CASE_EXPECT_TRUE(incoming != nullptr);
      if (incoming) incoming->reset();
      return 0;
    }
    return original ? original(node, conn) : 0;
  });

  std::vector<int32_t> timed_out;
  apps.node1.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &, const atapp::app::message_t &msg, int32_t code) {
        CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, code);
        timed_out.push_back(msg.type);
        return 0;
      });
  auto reset_callback = gsl::finally([&] { apps.node1.set_evt_on_forward_response(nullptr); });
  constexpr uint32_t kFailures = 3;
  const unsigned char payload[] = "retry";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  auto endpoint = apps.node1.mutable_endpoint(apps.node2_discovery);
  CASE_EXPECT_TRUE(endpoint != nullptr);
  if (!endpoint) return;
  CASE_EXPECT_EQ(0, apps.node1.send_message(id, 100, data));
  auto started = atapp::app::get_sys_now();
  for (uint32_t attempt = 1; attempt <= kFailures; ++attempt) {
    auto info = atapp::test_access::handle_info(connector, id);
    CASE_EXPECT_TRUE(info.exists);
    if (!info.exists) return;
    CASE_EXPECT_EQ(attempt, info.reconnect_retry_times);
    CASE_EXPECT_EQ(attempt, info.attempts);
    const auto delay = std::chrono::seconds(1u << attempt);
    CASE_EXPECT_TRUE(info.reconnect_next_timepoint >= started + delay);
    CASE_EXPECT_TRUE(info.reconnect_next_timepoint <= atapp::app::get_sys_now() + delay);
    CASE_EXPECT_EQ(1u, bus1->get_connection_timer_size());
    apps.pump_until([&]() { return bus1->get_connection_timer_size() == 0; });
    CASE_EXPECT_EQ(0u, bus1->get_connection_timer_size());
    CASE_EXPECT_EQ(attempt, accepted);
    CASE_EXPECT_TRUE(bus1->get_endpoint(id) == nullptr);

    // An ordinary topology refresh before the deadline must neither redial nor advance the budget.
    atapp::test_access::set_sys_now(info.reconnect_next_timepoint - std::chrono::seconds(1));
    apps.node1.tick();
    atapp::protocol::atapp_topology_info refresh;
    refresh.set_id(id);
    refresh.set_upstream_id(apps.upstream.get_app_id());
    refresh.set_pid(static_cast<int32_t>(attempt));
    atapp::test_access::put_topology_peer(apps.node1, refresh);
    CASE_EXPECT_EQ(0u, bus1->get_connection_timer_size());
    CASE_EXPECT_EQ(attempt, atapp::test_access::retry_times(connector, id));

    if (attempt == kFailures) {
      // The first message has expired. A new message must respect the shared deadline.
      CASE_EXPECT_TRUE(timed_out == std::vector<int32_t>({100}));
      CASE_EXPECT_EQ(0u, endpoint->get_pending_message_count());
      if (renew_demand) {
        bus2->set_on_new_connection_handle(original);
        CASE_EXPECT_EQ(0, apps.node1.send_message(id, 101, data));
        CASE_EXPECT_EQ(1u, endpoint->get_pending_message_count());
        CASE_EXPECT_EQ(0u, bus1->get_connection_timer_size());
      }
    }
    started = info.reconnect_next_timepoint;
    atapp::test_access::set_sys_now(started);
    apps.node1.tick();
  }
  CASE_EXPECT_EQ(kFailures, accepted);
  if (!renew_demand) {
    CASE_EXPECT_EQ(0u, bus1->get_connection_timer_size());
    atapp::test_access::set_sys_now(endpoint->get_gc_timepoint());
    apps.node1.tick();
    CASE_EXPECT_FALSE(atapp::test_access::has_handle(connector, id));
    return;
  }
  CASE_EXPECT_EQ(1u, bus1->get_connection_timer_size());
  CASE_EXPECT_EQ(4u, atapp::test_access::handle_info(connector, id).attempts);
  CASE_EXPECT_TRUE(endpoint->has_connection_handle());
  std::vector<int32_t> received;
  apps.node2.set_evt_on_forward_request(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg) {
        CASE_EXPECT_EQ(apps.node1.get_app_id(), sender.direct_source_id);
        received.push_back(msg.type);
        return 0;
      });
  CASE_EXPECT_EQ(0, apps.node1.send_message(endpoint->get_name(), 102, data));
  CASE_EXPECT_EQ(4u, atapp::test_access::handle_info(connector, id).attempts);
  CASE_EXPECT_EQ(1u, bus1->get_connection_timer_size());
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node2_discovery, 103, data));
  CASE_EXPECT_EQ(4u, atapp::test_access::handle_info(connector, id).attempts);
  CASE_EXPECT_EQ(1u, bus1->get_connection_timer_size());
  apps.pump_until([&]() { return received.size() >= 3; });
  CASE_EXPECT_TRUE(received == std::vector<int32_t>({101, 102, 103}));
  CASE_EXPECT_EQ(0u, endpoint->get_pending_message_count());
  CASE_EXPECT_TRUE(bus1->is_endpoint_available(id));
  CASE_EXPECT_EQ(0u, atapp::test_access::retry_times(connector, id));
}

CASE_TEST(atapp_direct_connect, reconnect_handshake_failure_consumes_one_attempt_per_dial) {
  check_failed_handshake_retries(false);
}

CASE_TEST(atapp_direct_connect, new_message_observes_backoff_after_timeout) { check_failed_handshake_retries(true); }
#endif

// ============================================================
// B.5: a real direct disconnect with no queued messages must not redial at any backoff boundary.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_reconnect_retry_backoff) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.full_setup_and_connect();

  auto n1_connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_connector != nullptr);
  if (!n1_connector) {
    return;
  }

  const auto id = apps.node2.get_app_id();
  const auto before = atapp::test_access::handle_info(n1_connector, id);
  CASE_EXPECT_EQ(0, apps.node2.get_bus_node()->disconnect(apps.node1.get_app_id()));
  CASE_EXPECT_EQ(0, apps.node1.get_bus_node()->disconnect(id));
  auto restore = gsl::finally([] { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  const auto now = atapp::app::get_sys_now();
  for (int elapsed : {2, 6, 14, 30, 46}) {
    atapp::test_access::set_sys_now(now + std::chrono::seconds(elapsed));
    apps.node1.tick();
    auto idle = atapp::test_access::handle_info(n1_connector, id);
    CASE_EXPECT_TRUE(idle.exists && idle.timer_handle.expired());
    CASE_EXPECT_EQ(before.attempts, idle.attempts);
    CASE_EXPECT_EQ(0u, apps.node1.get_bus_node()->get_connection_timer_size());
  }
  atapp::test_access::set_sys_now(apps.node1.get_endpoint(id)->get_gc_timepoint());
  apps.node1.tick();
  CASE_EXPECT_FALSE(atapp::test_access::has_handle(n1_connector, id));
#endif
}

// ============================================================
// B.6: a message with no usable direct channel expires exactly once.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_outage_timeout) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "set_sys_now() only available in Debug builds, skip" << '\n';
  return;
#else
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.full_setup_and_connect();

  // Setup forward response callback
  apps.node1.set_evt_on_forward_response([](atframework::atapp::app &,
                                            const atframework::atapp::app::message_sender_t &,
                                            const atframework::atapp::app::message_t &, int32_t error_code) {
    g_direct_test_ctx.last_forward_response_error = error_code;
    ++g_direct_test_ctx.forward_response_count;
    CASE_MSG_INFO() << "B.6: forward response error_code=" << error_code << '\n';
    return 0;
  });

  auto n1_connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_connector != nullptr);
  if (!n1_connector) {
    return;
  }

  // Sync jiffies timer
  apps.node1.tick();

  // Set handle unready and remove topology
  CASE_EXPECT_EQ(0, apps.node2.get_bus_node()->disconnect(apps.node1.get_app_id()));
  CASE_EXPECT_EQ(0, apps.node1.get_bus_node()->disconnect(apps.node2.get_app_id()));
  atapp::test_access::delete_topology_peer(apps.node1, apps.node2.get_app_id());

  // Verify lost topology flag is set
  CASE_EXPECT_TRUE(atapp::test_access::has_lost_topology(n1_connector, apps.node2.get_app_id()));

  // Verify handle is unready
  auto *ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(ep_node2 != nullptr);
  if (ep_node2 != nullptr) {
    CASE_EXPECT_TRUE(ep_node2->get_ready_connection_handle() == nullptr);
  }

  // Send a message — should go to pending queue
  char msg_data[] = "will-fail-B6";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 0;
  apps.node1.send_message(apps.node2.get_app_id(), 100, msg_span, &seq);

  ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
  if (ep_node2 != nullptr) {
    CASE_EXPECT_GT(ep_node2->get_pending_message_count(), static_cast<size_t>(0));
  }

  // Advance time past the message and topology deadlines
  auto now = atframework::atapp::app::get_sys_now();
  bool handle_removed = false;

  for (int i = 1; i <= 1000; ++i) {
    atframework::atapp::test_access::set_sys_now(now + std::chrono::milliseconds(i * 50));
    apps.node1.tick();
    if (!handle_removed && !atapp::test_access::has_handle(n1_connector, apps.node2.get_app_id())) {
      handle_removed = true;
      CASE_MSG_INFO() << "B.6: handle removed after " << i * 50 << "ms" << '\n';
    }
    if (handle_removed && g_direct_test_ctx.forward_response_count > 0) {
      break;
    }
  }

  CASE_EXPECT_TRUE(handle_removed);
  CASE_EXPECT_EQ(1, g_direct_test_ctx.forward_response_count);
  if (g_direct_test_ctx.forward_response_count > 0) {
    CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, g_direct_test_ctx.last_forward_response_error);
  }

  // Verify endpoint is cleaned up after GC (advance time further)
  atframework::atapp::test_access::set_sys_now(now + std::chrono::seconds(200));
  apps.node1.tick();

  ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(ep_node2 == nullptr);

  // Reset time
  atframework::atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
}

// ============================================================
// B.7: direct_prefer_direct_over_upstream
// Both upstream and direct paths available, verify direct connection
// is used (direct_source_id = node1, not upstream).
// Verify proxy_bus_id, and that both nodes share the same upstream.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_prefer_direct_over_upstream) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "test_access::proxy_bus_id() only available in Debug builds, skip"
                  << '\n';
  return;
#else
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.full_setup_and_connect();

  // Verify both nodes have upstream and it's the same upstream and connected
  auto bus1 = apps.node1.get_bus_node();
  auto bus2 = apps.node2.get_bus_node();
  CASE_EXPECT_TRUE(bus1 != nullptr);
  CASE_EXPECT_TRUE(bus2 != nullptr);
  if (bus1 && bus2) {
    auto *up1 = bus1->get_upstream_endpoint();
    auto *up2 = bus2->get_upstream_endpoint();
    CASE_EXPECT_TRUE(up1 != nullptr);
    CASE_EXPECT_TRUE(up2 != nullptr);
    if (up1 && up2) {
      CASE_EXPECT_EQ(up1->get_id(), up2->get_id());
      CASE_EXPECT_EQ(apps.upstream.get_app_id(), up1->get_id());
      CASE_MSG_INFO() << "B.7: node1 upstream=0x" << std::hex << up1->get_id() << ", node2 upstream=0x" << up2->get_id()
                      << std::dec << '\n';
    }
  }

  // Verify proxy_bus_id — should be 0 for direct connection (no proxy relay)
  auto n1_connector = apps.node1.get_atbus_connector();
  CASE_EXPECT_TRUE(n1_connector != nullptr);
  if (n1_connector) {
    auto proxy_id = atapp::test_access::proxy_bus_id(n1_connector, apps.node2.get_app_id());
    CASE_MSG_INFO() << "B.7: proxy_bus_id for node2 = 0x" << std::hex << proxy_id << std::dec << '\n';
    // Direct connection: proxy_bus_id should be 0 (data goes directly, not through upstream)
    CASE_EXPECT_EQ(static_cast<atframework::atapp::app_id_t>(0), proxy_id);
  }

  // Set up receive callback on node2 to track direct_source_id and data
  apps.node2.set_evt_on_forward_request([](atframework::atapp::app &,
                                           const atframework::atapp::app::message_sender_t &sender,
                                           const atframework::atapp::app::message_t &msg) {
    g_direct_test_ctx.received_direct_source_ids.push_back(sender.direct_source_id);
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_direct_test_ctx.received_messages.emplace_back(received.data(), received.size());
    ++g_direct_test_ctx.received_message_count;
    CASE_MSG_INFO() << "B.7: node2 received: " << received << ", direct_source=0x" << std::hex
                    << sender.direct_source_id << std::dec << '\n';
    return 0;
  });

  // Send message
  char msg_data[] = "prefer-direct-B7";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 0;
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node2.get_app_id(), 100, msg_span, &seq));

  apps.pump_until([&]() { return g_direct_test_ctx.received_message_count >= 1; });

  CASE_EXPECT_EQ(1, g_direct_test_ctx.received_message_count);

  // Verify received data content
  if (!g_direct_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("prefer-direct-B7", g_direct_test_ctx.received_messages[0]);
  }

  // Verify: direct_source_id should be node1 (direct connection), NOT upstream
  if (!g_direct_test_ctx.received_direct_source_ids.empty()) {
    CASE_EXPECT_EQ(apps.node1.get_app_id(), g_direct_test_ctx.received_direct_source_ids[0]);
    CASE_EXPECT_NE(apps.upstream.get_app_id(), g_direct_test_ctx.received_direct_source_ids[0]);
  }

  // Also verify the atbus endpoint exists for direct connection
  auto *ep_node2 = apps.node1.get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(ep_node2 != nullptr);
  if (ep_node2 != nullptr) {
    CASE_EXPECT_TRUE(ep_node2->get_ready_connection_handle() != nullptr);
  }
#endif
}

// ============================================================
// B.8: direct_prefer_direct_wait_discovery
// Allow direct connection, target discovery missing → wait →
// discovery arrives → direct connection established.
// Verify both nodes share the same upstream before send.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_prefer_direct_wait_discovery) {
#if defined(NDEBUG)
  CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "test_access::proxy_bus_id() only available in Debug builds, skip"
                  << '\n';
  return;
#else
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  apps.wait_for_upstream_connections();

  // Verify both nodes have upstream and it's the same upstream and connected
  auto bus1 = apps.node1.get_bus_node();
  auto bus2 = apps.node2.get_bus_node();
  CASE_EXPECT_TRUE(bus1 != nullptr);
  CASE_EXPECT_TRUE(bus2 != nullptr);
  if (bus1 && bus2) {
    auto *up1 = bus1->get_upstream_endpoint();
    auto *up2 = bus2->get_upstream_endpoint();
    CASE_EXPECT_TRUE(up1 != nullptr);
    CASE_EXPECT_TRUE(up2 != nullptr);
    if (up1 && up2) {
      CASE_EXPECT_EQ(up1->get_id(), up2->get_id());
      CASE_EXPECT_EQ(apps.upstream.get_app_id(), up1->get_id());
      CASE_MSG_INFO() << "B.8: node1 upstream=0x" << std::hex << up1->get_id() << ", node2 upstream=0x" << up2->get_id()
                      << std::dec << '\n';
    }
  }

  // Phase 1: Inject discovery for all EXCEPT node2's listen address
  apps.inject_discovery_without_node2();

  // Setup partial topology (without node2's direct connection info)
  atapp::test_access::put_parent_child(apps.upstream, apps.node1);
  atapp::test_access::put_topology_peer(apps.node2, apps.upstream.get_app_id(), 0);

  CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(apps.upstream_discovery));
  CASE_EXPECT_TRUE(apps.upstream.mutable_endpoint(apps.node1_discovery));

  // No node2 endpoint yet
  CASE_EXPECT_TRUE(apps.node1.get_endpoint(apps.node2.get_app_id()) == nullptr);

  // Phase 2: Node2 discovery arrives
  apps.inject_node2_discovery_later();

  apps.setup_topology();

  // Create endpoints
  CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(apps.node2_discovery));
  CASE_EXPECT_TRUE(apps.upstream.mutable_endpoint(apps.node2_discovery));
  CASE_EXPECT_TRUE(apps.node2.mutable_endpoint(apps.node1_discovery));
  CASE_EXPECT_TRUE(apps.node2.mutable_endpoint(apps.upstream_discovery));

  // Wait for direct connection
  apps.pump_until_direct_connected();

  // Set up receive callback on node2
  apps.node2.set_evt_on_forward_request([](atframework::atapp::app &,
                                           const atframework::atapp::app::message_sender_t &sender,
                                           const atframework::atapp::app::message_t &msg) {
    g_direct_test_ctx.received_direct_source_ids.push_back(sender.direct_source_id);
    auto received = gsl::string_view{reinterpret_cast<const char *>(msg.data.data()), msg.data.size()};
    g_direct_test_ctx.received_messages.emplace_back(received.data(), received.size());
    ++g_direct_test_ctx.received_message_count;
    CASE_MSG_INFO() << "B.8: node2 received: " << received << ", direct_source=0x" << std::hex
                    << sender.direct_source_id << std::dec << '\n';
    return 0;
  });

  // Send message — should go via direct connection
  char msg_data[] = "wait-discovery-B8";
  gsl::span<const unsigned char> msg_span{reinterpret_cast<const unsigned char *>(msg_data),
                                          static_cast<size_t>(strlen(msg_data))};
  uint64_t seq = 0;
  CASE_EXPECT_EQ(0, apps.node1.send_message(apps.node2.get_app_id(), 100, msg_span, &seq));

  apps.pump_until([&]() { return g_direct_test_ctx.received_message_count >= 1; });

  CASE_EXPECT_EQ(1, g_direct_test_ctx.received_message_count);

  // Verify received data content
  if (!g_direct_test_ctx.received_messages.empty()) {
    CASE_EXPECT_EQ("wait-discovery-B8", g_direct_test_ctx.received_messages[0]);
  }

  // Verify direct connection was used (direct_source_id = node1, not upstream)
  if (!g_direct_test_ctx.received_direct_source_ids.empty()) {
    CASE_EXPECT_EQ(apps.node1.get_app_id(), g_direct_test_ctx.received_direct_source_ids[0]);
    CASE_EXPECT_NE(apps.upstream.get_app_id(), g_direct_test_ctx.received_direct_source_ids[0]);
  }
#endif
}

// ============================================================
// B.9: direct_scope_mismatch_skip_connect
// node1(prod) and node2(other) are in different scopes.
// The scope mismatch must be detected before dialing: neither side may
// establish any atbus connection to the other.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_scope_mismatch_skip_connect) {
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  // 部署到不同 scope (等效于 yaml 中配置 metadata.scope)
  apps.node1.set_metadata_scope("prod");
  apps.node2.set_metadata_scope("other");

  apps.wait_for_upstream_connections();
  apps.inject_all_discovery();
  apps.setup_topology();
  apps.create_endpoints();

  // 给错误实现留出拨号时间: 若未跳过不可达地址, loopback 上注册流程会立即完成
  apps.pump_until([]() { return false; }, std::chrono::seconds(3));

  // 不可达判定发生在发起连接之前: 双方的 atbus 层都不得存在对端的 endpoint
  auto bus1 = apps.node1.get_bus_node();
  auto bus2 = apps.node2.get_bus_node();
  CASE_EXPECT_TRUE(bus1 != nullptr);
  CASE_EXPECT_TRUE(bus2 != nullptr);
  if (bus1) {
    CASE_EXPECT_TRUE(bus1->get_endpoint(apps.node2.get_app_id()) == nullptr);
  }
  if (bus2) {
    CASE_EXPECT_TRUE(bus2->get_endpoint(apps.node1.get_app_id()) == nullptr);
  }
}

// ============================================================
// B.10: direct_scope_match_connect
// node1 and node2 share scope "prod". The direct connection must be
// established with scope rules advertised and checked at every layer.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_scope_match_connect) {
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }

  // 等效于 yaml 中配置 metadata.scope="prod" 并生效到 atbus 配置
  apps.node1.set_metadata_scope("prod");
  apps.node2.set_metadata_scope("prod");
  for (auto *app : {&apps.node1, &apps.node2}) {
    auto bus = app->get_bus_node();
    CASE_EXPECT_TRUE(bus != nullptr);
    if (bus) {
      const auto &bus_conf = bus->get_conf();
      bus->reload_self_endpoint(app->get_metadata().scope(), bus_conf.namespace_name, bus_conf.node_labels,
                                gsl::span<const atbus::node::gateway_t>{bus_conf.gateway.data(),
                                                                        bus_conf.gateway.size()});
    }
  }

  apps.full_setup_and_connect();

  // scope 匹配时直连必须成功: 双方 atbus 层都存在对端的 endpoint
  auto bus1 = apps.node1.get_bus_node();
  auto bus2 = apps.node2.get_bus_node();
  CASE_EXPECT_TRUE(bus1 != nullptr);
  CASE_EXPECT_TRUE(bus2 != nullptr);
  if (bus1) {
    CASE_EXPECT_TRUE(bus1->get_endpoint(apps.node2.get_app_id()) != nullptr);
  }
  if (bus2) {
    CASE_EXPECT_TRUE(bus2->get_endpoint(apps.node1.get_app_id()) != nullptr);
  }
}

// ============================================================
// B.11: direct_discovery_update_refresh_bus_endpoint
// A discovery update must refresh the atbus endpoint's scope/namespace/
// labels/gateways. Labels and gateway match_labels keep only inherited
// labels; a peer without configured gateways gets listen-derived rules.
// ============================================================
CASE_TEST(atapp_direct_connect, direct_discovery_update_refresh_bus_endpoint) {
  reset_direct_test_context();

  direct_three_node_apps apps;
  if (!apps.init_all()) {
    return;
  }
  apps.full_setup_and_connect();

  auto bus1 = apps.node1.get_bus_node();
  CASE_EXPECT_TRUE(bus1 != nullptr);
  auto *atapp_ep = apps.node1.get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(atapp_ep != nullptr);
  if (!bus1 || nullptr == atapp_ep) {
    return;
  }

  // 基线: 直连建立后 atbus endpoint 已存在, 身份信息来自注册包(direct 配置无 scope)
  CASE_EXPECT_TRUE(bus1->get_endpoint(apps.node2.get_app_id()) != nullptr);

  // discovery 更新: 对端上报新的身份信息和 gateway 配置
  auto updated = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  {
    atapp::protocol::atapp_discovery info;
    apps.node2.pack(info);
    info.mutable_metadata()->set_scope("scope-x");
    info.mutable_metadata()->set_namespace_name("ns-x");
    (*info.mutable_metadata()->mutable_labels())["zone"] = "west";
    (*info.mutable_metadata()->mutable_labels())["extra"] = "skip";
    auto *gw = info.add_gateways();
    gw->set_address("ipv4://127.0.0.1:29999");
    gw->set_match_scope("scope-x");
    (*gw->mutable_match_labels())["zone"] = "west";
    (*gw->mutable_match_labels())["extra"] = "skip";
    updated->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  }
  apps.node1.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, updated);

  const auto *bus_ep = bus1->get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(bus_ep != nullptr);
  if (nullptr == bus_ep) {
    return;
  }

  // 身份信息以 discovery 为准刷新
  CASE_EXPECT_EQ(std::string("scope-x"), bus_ep->get_scope());
  CASE_EXPECT_EQ(std::string("ns-x"), bus_ep->get_namespace());

  // labels 只保留本端 inherited_labels 声明的 zone
  CASE_EXPECT_EQ(static_cast<size_t>(1), bus_ep->get_labels().size());
  {
    auto label_iter = bus_ep->get_labels().find("zone");
    CASE_EXPECT_TRUE(label_iter != bus_ep->get_labels().end() && label_iter->second == "west");
  }

  // gateway 同步刷新, match_labels 同样只保留继承标签
  CASE_EXPECT_EQ(static_cast<size_t>(1), bus_ep->get_gateway().size());
  if (!bus_ep->get_gateway().empty()) {
    const auto gateways = bus_ep->get_gateway();
    const auto &gw = gateways[0];
    CASE_EXPECT_EQ(std::string("ipv4://127.0.0.1:29999"), gw.address);
    CASE_EXPECT_EQ(std::string("scope-x"), gw.match_scope);
    CASE_EXPECT_EQ(static_cast<size_t>(1), gw.match_labels.size());
    auto label_iter = gw.match_labels.find("zone");
    CASE_EXPECT_TRUE(label_iter != gw.match_labels.end() && label_iter->second == "west");
    CASE_EXPECT_TRUE(gw.match_labels.end() == gw.match_labels.find("extra"));
  }
  // discovery 再次更新: 对端不再配置 gateway, 必须按 listen 地址合成隔离规则。
  // 生产路径上 watcher 对已有节点是原地复用同一实例做 copy_from(service_discovery_module 的
  // update_internal_watcher_event), 这里必须复用同一对象, 否则指针变化会掩盖 apply_discovery
  // 对同实例更新的处理
  {
    atapp::protocol::atapp_discovery listen_info;
    apps.node2.pack(listen_info);
    listen_info.mutable_metadata()->set_scope("scope-y");
    listen_info.mutable_metadata()->set_namespace_name("ns-y");
    updated->copy_from(listen_info, atapp::etcd_discovery_node::node_version(), 0);
  }
  // 普通发送复用无版本实例。原地修改须显式通知，不能每次查找都重建底层网关。
  CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(updated).get() == atapp_ep);
  CASE_EXPECT_EQ(std::string("scope-x"), bus_ep->get_scope());
  apps.node1.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, updated);

  bus_ep = bus1->get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(bus_ep != nullptr);
  if (nullptr == bus_ep) {
    return;
  }
  CASE_EXPECT_EQ(std::string("scope-y"), bus_ep->get_scope());
  const auto &listen_info = updated->get_discovery_info();
  const auto listen_gateways = bus_ep->get_gateway();
  CASE_EXPECT_EQ(static_cast<size_t>(listen_info.listen_size()), listen_gateways.size());
  for (int i = 0; i < listen_info.listen_size() && static_cast<size_t>(i) < listen_gateways.size(); ++i) {
    const auto &gw = listen_gateways[static_cast<size_t>(i)];
    CASE_EXPECT_EQ(listen_info.listen(i), gw.address);
    CASE_EXPECT_EQ(std::string("scope-y"), gw.match_scope);
    CASE_EXPECT_TRUE(gw.match_namespaces.end() != gw.match_namespaces.find("ns-y"));
  }

  // 换成另一份无版本快照时，首次查找仍要应用它。
  auto replacement = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto replacement_info = listen_info;
  replacement_info.mutable_metadata()->set_scope("replacement");
  replacement->copy_from(replacement_info, atapp::etcd_data_version{}, 0);
  CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(replacement).get() == atapp_ep);
  CASE_EXPECT_EQ(std::string("replacement"), bus_ep->get_scope());
  CASE_EXPECT_TRUE(apps.node1.mutable_endpoint(updated).get() == atapp_ep);
  CASE_EXPECT_EQ(std::string("scope-y"), bus_ep->get_scope());

  // 生产路径完整形态: 同实例 + 版本推进 + 内容变更, 版本不同则必须刷新
  {
    atapp::protocol::atapp_discovery versioned_info;
    apps.node2.pack(versioned_info);
    versioned_info.mutable_metadata()->set_scope("scope-z");
    auto *gw = versioned_info.add_gateways();
    gw->set_address("ipv4://127.0.0.1:29998");
    atapp::etcd_discovery_node::node_version bumped_version;
    bumped_version.create_revision = 10;
    bumped_version.modify_revision = 12;
    bumped_version.version = 3;
    updated->copy_from(versioned_info, bumped_version, 0);
  }
  apps.node1.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, updated);
  CASE_EXPECT_EQ(std::string("scope-z"), bus_ep->get_scope());
  CASE_EXPECT_EQ(static_cast<size_t>(1), bus_ep->get_gateway().size());
  if (!bus_ep->get_gateway().empty()) {
    const auto versioned_gateways = bus_ep->get_gateway();
    CASE_EXPECT_EQ(std::string("ipv4://127.0.0.1:29998"), versioned_gateways[0].address);
  }
}

// ============================================================
// B.12: direct_discovery_update_refresh_after_inherited_labels_reload
// apply_discovery 的同版本跳过必须由 discovery 版本和本端 bus.inherited_labels 指纹联合判定:
// 同版本(内容被原地改写)必须跳过, 版本推进必须刷新, reload 变更 inherited_labels 后同版本
// 也必须按新继承集重新过滤(回归: 只看版本会无限期保留旧过滤结果)
// ============================================================
CASE_TEST(atapp_direct_connect, direct_discovery_update_refresh_after_inherited_labels_reload) {
  reset_direct_test_context();

  // node1 的配置必须能被用例改写: 复制 atapp_test_direct_1.yaml 到临时文件, 从副本初始化,
  // reload 前改写副本中的 bus.inherited_labels
  std::string conf1_src = get_direct_test_conf_path("atapp_test_direct_1.yaml");
  std::string conf1_content;
  if (!atfw::util::file_system::get_file_content(conf1_content, conf1_src.c_str())) {
    CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << conf1_src << " not readable, skip this test" << '\n';
    return;
  }

  const std::string inherited_zone_line = "- \"zone\"";
  if (conf1_content.find(inherited_zone_line) == std::string::npos) {
    CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "inherited label zone not found in " << conf1_src
                    << ", skip this test" << '\n';
    return;
  }

  temp_conf_file_guard conf1_tmp;
  conf1_tmp.path = "atapp_test_direct_1_runtime_labels.tmp.yaml";
  {
    std::ofstream out(conf1_tmp.path.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
    out << conf1_content;
    if (!out.good()) {
      CASE_MSG_INFO() << CASE_MSG_FCOLOR(YELLOW) << "failed to write " << conf1_tmp.path << ", skip this test" << '\n';
      return;
    }
  }

  direct_three_node_apps apps;
  if (!apps.init_all(conf1_tmp.path)) {
    return;
  }
  apps.full_setup_and_connect();

  auto bus1 = apps.node1.get_bus_node();
  CASE_EXPECT_TRUE(bus1 != nullptr);
  auto *atapp_ep = apps.node1.get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(atapp_ep != nullptr);
  if (!bus1 || nullptr == atapp_ep) {
    return;
  }

  atapp::etcd_discovery_node::node_version version;
  version.create_revision = 100;
  version.modify_revision = 100;
  version.version = 1;

  // v1: zone=west + extra=skip, gateway match_labels 相同集合
  auto updated = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  {
    atapp::protocol::atapp_discovery info;
    apps.node2.pack(info);
    info.mutable_metadata()->set_scope("scope-x");
    info.mutable_metadata()->set_namespace_name("ns-x");
    (*info.mutable_metadata()->mutable_labels())["zone"] = "west";
    (*info.mutable_metadata()->mutable_labels())["extra"] = "skip";
    auto *gw = info.add_gateways();
    gw->set_address("ipv4://127.0.0.1:29999");
    gw->set_match_scope("scope-x");
    (*gw->mutable_match_labels())["zone"] = "west";
    (*gw->mutable_match_labels())["extra"] = "skip";
    updated->copy_from(info, version, 0);
  }
  apps.node1.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, updated);

  const auto *bus_ep = bus1->get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(bus_ep != nullptr);
  if (nullptr == bus_ep) {
    return;
  }

  // 初始 inherited_labels=[zone]: 只保留 zone
  CASE_EXPECT_EQ(std::string("scope-x"), bus_ep->get_scope());
  CASE_EXPECT_EQ(static_cast<size_t>(1), bus_ep->get_labels().size());
  CASE_EXPECT_TRUE(bus_ep->get_labels().end() == bus_ep->get_labels().find("extra"));

  // 同版本调用(内容已原地改写为 scope-skip/zone=changed)必须跳过: 保持 v1 的过滤结果
  atapp::protocol::atapp_discovery skip_info;
  apps.node2.pack(skip_info);
  skip_info.mutable_metadata()->set_scope("scope-skip");
  skip_info.mutable_metadata()->set_namespace_name("ns-skip");
  (*skip_info.mutable_metadata()->mutable_labels())["zone"] = "changed";
  (*skip_info.mutable_metadata()->mutable_labels())["extra"] = "skip";
  {
    auto *gw = skip_info.add_gateways();
    gw->set_address("ipv4://127.0.0.1:29997");
    gw->set_match_scope("scope-skip");
    (*gw->mutable_match_labels())["zone"] = "changed";
    (*gw->mutable_match_labels())["extra"] = "skip";
  }
  updated->copy_from(skip_info, version, 0);
  apps.node1.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, updated);
  CASE_EXPECT_EQ(std::string("scope-x"), bus_ep->get_scope());
  {
    auto label_iter = bus_ep->get_labels().find("zone");
    CASE_EXPECT_TRUE(label_iter != bus_ep->get_labels().end() && label_iter->second == "west");
  }

  // 版本推进必须刷新为 v2 内容, 此时仍按 inherited_labels=[zone] 过滤。
  // copy_from 才会更新节点内记录的版本, 只改本地 version 变量不会生效
  ++version.modify_revision;
  ++version.version;
  updated->copy_from(skip_info, version, 0);
  apps.node1.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, updated);
  CASE_EXPECT_EQ(std::string("scope-skip"), bus_ep->get_scope());
  CASE_EXPECT_EQ(static_cast<size_t>(1), bus_ep->get_labels().size());
  {
    auto label_iter = bus_ep->get_labels().find("zone");
    CASE_EXPECT_TRUE(label_iter != bus_ep->get_labels().end() && label_iter->second == "changed");
  }
  CASE_EXPECT_EQ(static_cast<size_t>(1), bus_ep->get_gateway().size());
  if (!bus_ep->get_gateway().empty()) {
    CASE_EXPECT_EQ(static_cast<size_t>(1), bus_ep->get_gateway()[0].match_labels.size());
  }

  // reload 变更 inherited_labels 为 [zone, extra]: 即使 discovery 版本不变, 下一次
  // apply_discovery 也必须按新继承集重新过滤
  {
    std::string reloaded_content = conf1_content;
    size_t insert_pos = reloaded_content.find(inherited_zone_line);
    reloaded_content.insert(insert_pos + inherited_zone_line.size(), "\n      - \"extra\"");
    std::ofstream out(conf1_tmp.path.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
    out << reloaded_content;
    if (!out.good()) {
      CASE_MSG_INFO() << CASE_MSG_FCOLOR(RED) << "failed to rewrite " << conf1_tmp.path << '\n';
      return;
    }
  }
  CASE_EXPECT_EQ(0, apps.node1.reload());

  apps.node1.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, updated);
  bus_ep = bus1->get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(bus_ep != nullptr);
  if (nullptr == bus_ep) {
    return;
  }
  CASE_EXPECT_EQ(static_cast<size_t>(2), bus_ep->get_labels().size());
  {
    auto label_iter = bus_ep->get_labels().find("zone");
    CASE_EXPECT_TRUE(label_iter != bus_ep->get_labels().end() && label_iter->second == "changed");
    label_iter = bus_ep->get_labels().find("extra");
    CASE_EXPECT_TRUE(label_iter != bus_ep->get_labels().end() && label_iter->second == "skip");
  }
  const auto final_gateways = bus_ep->get_gateway();
  CASE_EXPECT_EQ(static_cast<size_t>(1), final_gateways.size());
  if (!final_gateways.empty()) {
    CASE_EXPECT_EQ(static_cast<size_t>(2), final_gateways[0].match_labels.size());
    CASE_EXPECT_TRUE(final_gateways[0].match_labels.end() != final_gateways[0].match_labels.find("extra"));
  }

  // 再次 reload, 仅把 inherited_labels 换成 [extra, zone](同一集合, 顺序不同):
  // apply_configure 排序后指纹不变, 同版本跳过必须继续生效, 探测内容不得被应用
  {
    std::string reordered_content = conf1_content;
    size_t insert_pos = reordered_content.find(inherited_zone_line);
    size_t line_begin = reordered_content.rfind('\n', insert_pos);
    reordered_content.insert(line_begin == std::string::npos ? 0 : line_begin + 1, "      - \"extra\"\n");
    std::ofstream out(conf1_tmp.path.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
    out << reordered_content;
    if (!out.good()) {
      CASE_MSG_INFO() << CASE_MSG_FCOLOR(RED) << "failed to rewrite " << conf1_tmp.path << '\n';
      return;
    }
  }
  CASE_EXPECT_EQ(0, apps.node1.reload());

  atapp::protocol::atapp_discovery reorder_probe_info;
  apps.node2.pack(reorder_probe_info);
  reorder_probe_info.mutable_metadata()->set_scope("scope-reorder-probe");
  updated->copy_from(reorder_probe_info, version, 0);
  apps.node1.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, updated);

  bus_ep = bus1->get_endpoint(apps.node2.get_app_id());
  CASE_EXPECT_TRUE(bus_ep != nullptr);
  if (nullptr == bus_ep) {
    return;
  }
  CASE_EXPECT_EQ(std::string("scope-skip"), bus_ep->get_scope());
}
