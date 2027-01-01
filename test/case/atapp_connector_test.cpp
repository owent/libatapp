// Copyright 2026 atframework

#include <atframe/atapp.h>
#include <atframe/modules/service_discovery_module.h>

#include <common/file_system.h>

#include <gsl/util>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "./atapp_test_access.h"
#include "frame/test_macros.h"

namespace {
static void check_retry_during_bind(bool subscribe) {
  struct test_connector : atapp::atapp_connector_impl {
    explicit test_connector(atapp::app &owner) : atapp_connector_impl(owner) { register_protocol("retry"); }

    uint32_t get_address_type(const atbus::channel::channel_address_t &) const noexcept override {
      return static_cast<uint32_t>(address_type_t::kDuplex);
    }

    int32_t on_start_connect(const atapp::etcd_discovery_node &, atapp::atapp_endpoint &endpoint,
                             const atbus::channel::channel_address_t &,
                             const atapp::atapp_connection_handle::ptr_t &handle) override {
      if (++attempts == 1) return -1;
      if (attempts == 2) {
        if (subscribe_on_bind) {
          endpoint.request_pending_message_notification();
        }
        get_owner()->trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, endpoint.get_discovery());
        const unsigned char payload[] = "nested";
        CASE_EXPECT_EQ(0, get_owner()->send_message(endpoint.get_id(), 101,
                                                    gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
        CASE_EXPECT_TRUE(queue_sizes.empty());
      }
      pending = handle;
      return 0;
    }

    void on_pending_messages_changed(atapp::atapp_endpoint &endpoint) override {
      queue_sizes.push_back(endpoint.get_pending_message_count());
    }

    bool subscribe_on_bind = false;
    std::vector<size_t> queue_sizes;
    int attempts = 0;
    atapp::atapp_connection_handle::ptr_t pending;
  };

  std::string path;
  atfw::util::file_system::dirname(__FILE__, 0, path);
  path += "/atapp_test_1.yaml";
  const char *args[] = {"app", "-c", path.c_str(), "start"};
  atapp::app app;
  CASE_EXPECT_EQ(0, app.init(nullptr, 4, args, nullptr));
  auto connector = app.add_connector<test_connector>();
  connector->subscribe_on_bind = subscribe;
  atapp::protocol::atapp_discovery info;
  info.set_id(2);
  info.add_listen("retry://localhost:1");
  auto discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  const unsigned char payload[] = "retry";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(discovery, 99, data));
  CASE_EXPECT_EQ(1, connector->attempts);
  // Same-tick retry after a failed connect without handle must be throttled.
  CASE_EXPECT_EQ(0, app.send_message(info.id(), 100, data));
  CASE_EXPECT_EQ(1, connector->attempts);

#if !defined(NDEBUG)
  auto restore_time =
      gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  atapp::test_access::set_sys_now(atapp::app::get_sys_now() + app.get_configure_timer_interval());
#else
  auto deadline = atapp::app::get_sys_now() + app.get_configure_timer_interval();
  while (atapp::app::get_sys_now() < deadline) {
    CASE_THREAD_SLEEP_MS(2);
    atfw::util::time::time_utility::update();
  }
#endif

  CASE_EXPECT_EQ(0, app.send_message(info.id(), 100, data));
  CASE_EXPECT_EQ(2, connector->attempts);
  // Two queued messages, the nested send before binding, then the outer send after binding.
  const auto expected = subscribe ? std::vector<size_t>{4} : std::vector<size_t>{};
  CASE_EXPECT_TRUE(connector->queue_sizes == expected);
  CASE_EXPECT_EQ(0, app.send_message(discovery, 102, data));
  CASE_EXPECT_EQ(2, connector->attempts);
  CASE_EXPECT_TRUE(connector->queue_sizes == expected);
  auto *endpoint = app.get_endpoint(info.id());
  CASE_EXPECT_TRUE(endpoint && endpoint->has_connection_handle());
  if (endpoint) CASE_EXPECT_EQ(5u, endpoint->get_pending_message_count());
}

struct pending_test_connector : atapp::atapp_connector_impl {
  explicit pending_test_connector(atapp::app &owner) : atapp_connector_impl(owner) {
    register_protocol("fail");
    register_protocol("ready");
  }

  uint32_t get_address_type(const atbus::channel::channel_address_t &) const noexcept override {
    return static_cast<uint32_t>(address_type_t::kDuplex);
  }

  int32_t on_start_connect(const atapp::etcd_discovery_node &, atapp::atapp_endpoint &,
                           const atbus::channel::channel_address_t &addr,
                           const atapp::atapp_connection_handle::ptr_t &handle) override {
    ++attempts;
    if (addr.scheme != "ready") {
      return -1;
    }
    connection = handle;
    connection->set_ready();
    return 0;
  }

  int32_t on_send_forward_request(atapp::atapp_connection_handle *, int32_t type, uint64_t *,
                                  gsl::span<const unsigned char>, const atapp::protocol::atapp_metadata *) override {
    sent.push_back(type);
    send_ticks.push_back(get_owner()->get_last_tick_time());
    return on_send ? on_send() : 0;
  }

  void on_pending_messages_changed(atapp::atapp_endpoint &endpoint) override {
    queue_sizes.push_back(endpoint.get_pending_message_count());
    if (close_on_notification != nullptr) {
      close_on_notification->close();
    }
  }

  int attempts = 0;
  std::function<int32_t()> on_send;
  atapp::atapp_connection_handle *close_on_notification = nullptr;
  std::vector<size_t> queue_sizes;
  atapp::atapp_connection_handle::ptr_t connection;
  std::vector<int32_t> sent;
  std::vector<atfw::util::time::time_utility::raw_time_t> send_ticks;
};

struct pending_test_apps {
  atapp::app app;
  std::shared_ptr<pending_test_connector> connector;
  atapp::protocol::atapp_discovery info;
  atapp::etcd_discovery_node::ptr_t discovery;

  template <class Connector = pending_test_connector>
  bool init(const char *address = "fail://localhost:1") {
    std::string path;
    atfw::util::file_system::dirname(__FILE__, 0, path);
    path += "/atapp_test_1.yaml";
    const char *args[] = {"app", "-c", path.c_str(), "start"};
    if (0 != app.init(nullptr, 4, args, nullptr)) return false;
    connector = app.add_connector<Connector>();
    info.set_id(0x902);
    info.set_name("handleless-target");
    info.add_listen(address);
    discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
    return connector != nullptr;
  }
};

// Feed decoded watch responses through the same merge and snapshot code as etcd.
static void watch_event(const atapp::etcd_watcher::watch_event_fn_t &watch, const std::string &key,
                        const std::string &value, int64_t revision, bool snapshot = false) {
  atapp::etcd_response_header header{};
  header.revision = revision;
  atapp::etcd_watcher::response_t body{};
  body.snapshot = snapshot;
  body.events.resize(1);
  auto &event = body.events.front();
  event.evt_type = value.empty() ? atapp::etcd_watch_event::kDelete : atapp::etcd_watch_event::kPut;
  event.kv.key = key;
  event.kv.value = value;
  event.kv.mod_revision = revision;
  if (!value.empty()) {
    event.kv.create_revision = revision;
    event.kv.version = 1;
  }
  watch(header, body);
}

static void check_watch_replacement(bool snapshot) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto module = app.get_service_discovery_module();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = module->create_discovery_watcher_callback_list_wrapper(context);
  int deletes = 0;
  auto callback = module->add_on_node_discovery_event(
      [&](atapp::etcd_discovery_action_t action, const atapp::etcd_discovery_node::ptr_t &) {
        if (action == atapp::etcd_discovery_action_t::kDelete) ++deletes;
      });
  auto cleanup = gsl::finally([&]() { module->remove_on_node_event(callback); });
  watch_event(*watch, "/by_id/worker-2", R"({"id":2,"name":"worker","listen":["ready://localhost:2"]})", 1);
  auto old = app.mutable_endpoint(app.get_discovery_node_by_id(2));
  CASE_EXPECT_TRUE(old && old->get_ready_connection_handle() != nullptr);
  atapp::atapp_endpoint::weak_ptr_t observer = old;
  old.reset();
  watch_event(*watch, "/by_id/worker-3", R"({"id":3,"name":"worker","listen":["ready://localhost:1"]})", 2, snapshot);
  if (!snapshot) {
    CASE_EXPECT_FALSE(observer.expired());
    watch_event(*watch, "/by_id/worker-2", "", 3);
  }
  CASE_EXPECT_TRUE(observer.expired());
  CASE_EXPECT_TRUE(app.get_endpoint(2) == nullptr);
  CASE_EXPECT_TRUE(fixture.connector->connection && fixture.connector->connection->is_closing());
  auto current = app.get_discovery_node_by_id(3);
  CASE_EXPECT_TRUE(current != nullptr);
  CASE_EXPECT_TRUE(current == app.get_discovery_node_by_name("worker"));
  CASE_EXPECT_EQ(0, deletes);
  const unsigned char data[] = "test";
  CASE_EXPECT_EQ(0,
                 app.send_message(std::string("worker"), 101, gsl::span<const unsigned char>{data, sizeof(data) - 1}));
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101}));
  watch_event(*watch, "/by_id/worker-3", "", 4);
  CASE_EXPECT_EQ(1, deletes);
  CASE_EXPECT_TRUE(!app.get_discovery_node_by_id(3) && !app.get_endpoint("worker"));
}
}  // namespace

CASE_TEST(atapp_connector, lifecycle_runs_once_per_registered_connector) {
  struct lifecycle_connector : atapp::atapp_connector_impl {
    explicit lifecycle_connector(atapp::app &owner) : atapp_connector_impl(owner) {}

    uint32_t get_address_type(const atbus::channel::channel_address_t &) const noexcept override {
      return static_cast<uint32_t>(address_type_t::kDuplex);
    }
    void reload() override { ++reloads; }
    void tick() override {
      ++ticks;
      if (register_child) {
        register_child = false;
        child = get_owner()->add_connector<lifecycle_connector>();
      }
    }

    int ticks = 0;
    int reloads = 0;
    bool register_child = false;
    std::shared_ptr<lifecycle_connector> child;
  };

  std::string path;
  atfw::util::file_system::dirname(__FILE__, 0, path);
  path += "/atapp_test_1.yaml";
  const char *args[] = {"app", "-c", path.c_str(), "start"};
  atapp::app app;
  auto first = app.add_connector<lifecycle_connector>();
  auto second = app.add_connector<lifecycle_connector>();
  CASE_EXPECT_EQ(0, app.init(nullptr, 4, args, nullptr));
  CASE_EXPECT_EQ(1, first->reloads);
  CASE_EXPECT_EQ(1, second->reloads);

  // A loopback message keeps the internal processing loop active for another round.
  const unsigned char payload[] = "tick";
  CASE_EXPECT_EQ(0,
                 app.send_message(app.get_app_id(), 1, gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
  const auto first_ticks = first->ticks;
  const auto second_ticks = second->ticks;
  first->register_child = true;
  app.tick();
  CASE_EXPECT_EQ(first_ticks + 1, first->ticks);
  CASE_EXPECT_EQ(second_ticks + 1, second->ticks);
  CASE_EXPECT_TRUE(first->child != nullptr);
  if (!first->child) {
    return;
  }
  CASE_EXPECT_EQ(0, first->child->ticks);
  app.tick();
  CASE_EXPECT_EQ(1, first->child->ticks);
  CASE_EXPECT_EQ(0, app.reload());
  CASE_EXPECT_EQ(2, first->reloads);
  CASE_EXPECT_EQ(2, second->reloads);
  CASE_EXPECT_EQ(1, first->child->reloads);
}

CASE_TEST(atapp_connector, late_delete_preserves_replacement) { check_watch_replacement(false); }

CASE_TEST(atapp_connector, snapshot_preserves_replacement) { check_watch_replacement(true); }

CASE_TEST(atapp_connector, topology_without_discovery_rejects_send_by_id) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  auto &app = fixture.app;
  auto module = app.get_service_discovery_module();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto topology = module->create_topology_watcher_callback_list_wrapper(context);
  auto discovery = module->create_discovery_watcher_callback_list_wrapper(context);
  watch_event(*topology, "/topology/worker-2", R"({"id":2,"name":"worker"})", 1);
  const unsigned char payload[] = "waiting";
  auto data = gsl::span<const unsigned char>{payload, sizeof(payload) - 1};
  app.disable_fallback_to_atbus_connector();
  CASE_EXPECT_EQ(EN_ATBUS_ERR_ATNODE_NOT_FOUND, app.send_message(2, 100, data));
  CASE_EXPECT_TRUE(app.get_endpoint(2) == nullptr);
  app.enable_fallback_to_atbus_connector();
  CASE_EXPECT_EQ(EN_ATBUS_ERR_ATNODE_NOT_FOUND, app.send_message(2, 101, data));
  CASE_EXPECT_TRUE(app.get_endpoint(2) == nullptr);
  CASE_EXPECT_EQ(0u, app.get_bus_node()->get_connection_timer_size());
  watch_event(*discovery, "/by_id/worker-2", R"({"id":2,"name":"worker","listen":["ready://localhost:2"]})", 2);
  app.tick();
  CASE_EXPECT_TRUE(app.get_endpoint(2) == nullptr);
  CASE_EXPECT_EQ(0, fixture.connector->attempts);
  CASE_EXPECT_TRUE(fixture.connector->sent.empty());

  // Only an explicit resend may create the endpoint and deliver the message.
  CASE_EXPECT_EQ(0, app.send_message(2, 101, data));
  CASE_EXPECT_EQ(0, app.send_message(2, 102, data));
  auto *ep = app.get_endpoint(2);
  CASE_EXPECT_TRUE(ep != nullptr);
  if (ep == nullptr) {
    return;
  }
  CASE_EXPECT_EQ(ep, app.get_endpoint("worker"));
  CASE_EXPECT_EQ(2u, ep->get_id());
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(1, fixture.connector->attempts);
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101, 102}));
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101, 102}));
}
#if !defined(NDEBUG)

CASE_TEST(atapp_connector, metadata_put_keeps_binding_throttle) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  auto restore = gsl::finally([] { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  auto &app = fixture.app;
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = app.get_service_discovery_module()->create_discovery_watcher_callback_list_wrapper(context);
  const char *key = "/by_id/worker-2";
  watch_event(*watch, key, R"({"id":2,"name":"worker","listen":["fail://localhost:1"]})", 1);
  const unsigned char payload[] = "waiting";
  const auto data = gsl::span<const unsigned char>{payload, sizeof(payload) - 1};
  const auto now = atapp::app::get_sys_now();
  CASE_EXPECT_EQ(0, app.send_message(2, 101, data));
  CASE_EXPECT_EQ(1, fixture.connector->attempts);
  watch_event(*watch, key, R"({"id":2,"name":"worker","listen":["fail://localhost:1"],"metadata":{"name":"new"}})", 2);
  atapp::test_access::set_sys_now(now);
  CASE_EXPECT_EQ(0, app.send_message(2, 102, data));
  auto *ep = app.get_endpoint(2);
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_discovery());
  if (ep == nullptr || !ep->get_discovery()) {
    return;
  }
  CASE_EXPECT_EQ("new", ep->get_discovery()->get_discovery_info().metadata().name());
  CASE_EXPECT_EQ(1, fixture.connector->attempts);
  CASE_EXPECT_EQ(2u, ep->get_pending_message_count());

  // A changed ingress can bind immediately, even in the same tick.
  watch_event(*watch, key, R"({"id":2,"name":"worker","listen":["ready://localhost:1"]})", 3);
  atapp::test_access::set_sys_now(now);
  CASE_EXPECT_EQ(0, app.send_message(2, 103, data));
  CASE_EXPECT_EQ(2, fixture.connector->attempts);
  atapp::test_access::set_sys_now(app.get_next_tick_time() + app.get_configure_timer_interval());
  app.tick();
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101, 102, 103}));
}

CASE_TEST(atapp_connector, replaced_name_waits_for_incremental_discovery_before_cleanup) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  auto &app = fixture.app;
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = app.get_service_discovery_module()->create_discovery_watcher_callback_list_wrapper(context);
  watch_event(*watch, "/by_id/worker-2", R"({"id":2,"name":"worker","listen":["ready://localhost:2"]})", 1);
  auto old = app.mutable_endpoint(app.get_discovery_node_by_id(2));
  CASE_EXPECT_TRUE(old && old->get_ready_connection_handle() != nullptr);
  if (!old) return;
  watch_event(*watch, "/by_id/worker-3", R"({"id":3,"name":"worker"})", 2);
  CASE_EXPECT_EQ(old.get(), app.get_endpoint(2));
  atapp::test_access::set_sys_now(app.get_next_tick_time());
  app.tick();
  // An incremental update rescues the old ID before its grace period ends.
  watch_event(*watch, "/by_id/backup-2", R"({"id":2,"name":"backup","listen":["ready://localhost:2"]})", 3);
  atapp::test_access::set_sys_now(old->get_gc_timepoint());
  app.tick();
  CASE_EXPECT_EQ(old.get(), app.get_endpoint(2));
  CASE_EXPECT_EQ(old.get(), app.get_endpoint("backup"));
  CASE_EXPECT_TRUE(old->get_ready_connection_handle() != nullptr);
  // Lose the old DELETE and receive no further updates for 2.
  watch_event(*watch, "/by_id/backup-4", R"({"id":4,"name":"backup"})", 4);
  const auto deadline = old->get_gc_timepoint();
  CASE_EXPECT_TRUE(deadline > app.get_last_tick_time());
  atapp::test_access::set_sys_now(deadline - std::chrono::seconds(1));
  app.tick();
  CASE_EXPECT_EQ(old.get(), app.get_endpoint(2));
  const unsigned char payload[] = "active";
  CASE_EXPECT_EQ(0, app.send_message(2, 101, gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
  const auto after_send = old->get_gc_timepoint();
  CASE_EXPECT_TRUE(after_send > deadline);
  atapp::test_access::set_sys_now(deadline);
  app.tick();
  CASE_EXPECT_EQ(old.get(), app.get_endpoint(2));
  atapp::app::message_sender_t sender;
  sender.id = 2;
  sender.remote = old.get();
  app.trigger_event_on_forward_request(sender, atapp::app::message_t());
  const auto after_receive = old->get_gc_timepoint();
  CASE_EXPECT_TRUE(after_receive > after_send);
  atapp::test_access::set_sys_now(after_send);
  app.tick();
  CASE_EXPECT_EQ(old.get(), app.get_endpoint(2));
  atapp::atapp_endpoint::weak_ptr_t observer = old;
  old.reset();
  atapp::test_access::set_sys_now(after_receive);
  app.tick();
  CASE_EXPECT_TRUE(observer.expired());
  CASE_EXPECT_TRUE(app.get_endpoint(2) == nullptr);
  CASE_EXPECT_TRUE(fixture.connector->connection && fixture.connector->connection->is_closing());
  CASE_EXPECT_TRUE(app.get_discovery_node_by_id(4) != nullptr);
  CASE_EXPECT_TRUE(app.get_discovery_node_by_id(4) == app.get_discovery_node_by_name("backup"));
}
#endif

CASE_TEST(atapp_connector, older_snapshot_preserves_newer_registration) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto module = app.get_service_discovery_module();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto by_id = module->create_discovery_watcher_callback_list_wrapper(context);
  auto by_name = module->create_discovery_watcher_callback_list_wrapper(context);
  watch_event(*by_name, "/by_name/worker-2", R"({"id":2,"name":"worker","listen":["ready://localhost:1"]})", 30, true);
  auto ep = app.mutable_endpoint(app.get_discovery_node_by_id(2));
  CASE_EXPECT_TRUE(ep && ep->get_ready_connection_handle() != nullptr);
  if (!ep) return;
  atapp::etcd_response_header header{};
  atapp::etcd_watcher::response_t empty{};
  empty.snapshot = true;
  header.revision = 29;
  (*by_id)(header, empty);
  CASE_EXPECT_TRUE(app.get_discovery_node_by_id(2) == ep->get_discovery());
  CASE_EXPECT_EQ(ep.get(), app.get_endpoint(2));
  CASE_EXPECT_TRUE(ep->get_ready_connection_handle() != nullptr);
  header.revision = 31;
  (*by_id)(header, empty);
  CASE_EXPECT_TRUE(!app.get_discovery_node_by_id(2) && !app.get_endpoint(2));
  CASE_EXPECT_FALSE(ep->has_connection_handle());
}

CASE_TEST(atapp_connector, topology_recovers_after_transient_cycle) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  auto &app = fixture.app;
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto module = app.get_service_discovery_module();
  auto watch = module->create_topology_watcher_callback_list_wrapper(context);
  auto parent = [&](uint64_t id) -> uint64_t {
    auto peer = app.get_topology_peer(id);
    return peer && peer->get_upstream() ? peer->get_upstream()->get_bus_id() : 0;
  };
  watch_event(*watch, "/topology/a-2", R"({"id":2,"name":"a","upstream_id":5})", 1);
  watch_event(*watch, "/topology/b-4", R"({"id":4,"name":"b","upstream_id":2})", 1);
  CASE_EXPECT_EQ(5u, parent(2));
  CASE_EXPECT_EQ(2u, parent(4));
  // 旧边 4 → 2 尚未移除，总线先拒绝 2 → 4。下一条更新只涉及 4。
  watch_event(*watch, "/topology/a-2", R"({"id":2,"name":"a","upstream_id":4})", 2);
  CASE_EXPECT_EQ(5u, parent(2));
  watch_event(*watch, "/topology/b-4", R"({"id":4,"name":"b","upstream_id":5})", 3);
  CASE_EXPECT_EQ(4u, parent(2));
  CASE_EXPECT_EQ(5u, parent(4));
  // 冲突期间的新值替换旧请求，删除不能被迟到的重试撤销。
  watch_event(*watch, "/topology/b-4", R"({"id":4,"name":"b","upstream_id":2})", 4);
  watch_event(*watch, "/topology/b-4", R"({"id":4,"name":"b","upstream_id":7})", 5);
  watch_event(*watch, "/topology/a-2", R"({"id":2,"name":"a","upstream_id":5})", 6);
  CASE_EXPECT_EQ(7u, parent(4));
  watch_event(*watch, "/topology/a-2", R"({"id":2,"name":"a","upstream_id":2})", 7);
  watch_event(*watch, "/topology/a-2", "", 8);
  watch_event(*watch, "/topology/b-4", R"({"id":4,"name":"b","upstream_id":5})", 9);
  CASE_EXPECT_EQ(0u, parent(2));
  CASE_EXPECT_EQ(0u, module->get_topology_info_set().count(2));
}

CASE_TEST(atapp_connector, topology_retries_conflicts_after_batch) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  auto &app = fixture.app;
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto module = app.get_service_discovery_module();
  auto watch = module->create_topology_watcher_callback_list_wrapper(context);
  watch_event(*watch, "/topology/a-2", R"({"id":2,"name":"a","upstream_id":5})", 1);
  watch_event(*watch, "/topology/b-4", R"({"id":4,"name":"b","upstream_id":2})", 2);
  auto parent = [&]() -> uint64_t {
    auto peer = app.get_topology_peer(2);
    return peer && peer->get_upstream() ? peer->get_upstream()->get_bus_id() : 0;
  };

  // 2 → 4 initially conflicts with 4 → 2. Moving 4 clears the cycle, but retries wait for the final event.
  std::vector<uint64_t> observed;
  auto callback = module->add_on_topology_info_event(
      [&](atapp::etcd_watch_event, const auto &, const auto &) { observed.push_back(parent()); });
  auto cleanup = gsl::finally([&] { module->remove_on_topology_info_event(callback); });
  atapp::etcd_response_header header{};
  header.revision = 2;
  atapp::etcd_watcher::response_t batch{};
  auto put = [&](const char *key, const char *value) {
    batch.events.emplace_back();
    auto &event = batch.events.back();
    event.evt_type = atapp::etcd_watch_event::kPut;
    event.kv.key = key;
    event.kv.value = value;
    event.kv.create_revision = 1;
    event.kv.mod_revision = ++header.revision;
    event.kv.version = 2;
  };
  put("/topology/a-2", R"({"id":2,"name":"a","upstream_id":4})");
  put("/topology/b-4", R"({"id":4,"name":"b","upstream_id":5})");
  put("/topology/c-6", R"({"id":6,"name":"c","upstream_id":5})");
  (*watch)(header, batch);
  CASE_EXPECT_TRUE(observed == std::vector<uint64_t>({5, 5, 5}));
  CASE_EXPECT_EQ(4u, parent());
}

CASE_TEST(atapp_connector, old_key_delete_preserves_renamed_peer) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto module = app.get_service_discovery_module();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = module->create_discovery_watcher_callback_list_wrapper(context);
  auto topology = module->create_topology_watcher_callback_list_wrapper(context);
  for (auto *event : {watch.get(), topology.get()}) {
    watch_event(*event, "/old-4", R"({"id":4,"name":"old"})", 1);
    watch_event(*event, "/new-4", R"({"id":4,"name":"new"})", 2);
    watch_event(*event, "/old-4", "", 3);
  }
  CASE_EXPECT_TRUE(app.get_discovery_node_by_name("new") != nullptr);
  CASE_EXPECT_TRUE(module->get_topology_info_set().count(4) == 1);
  CASE_EXPECT_TRUE(app.get_bus_node()->get_topology_registry()->get_peer(4) != nullptr);
  watch_event(*watch, "/new-4", "", 4);
  watch_event(*topology, "/new-4", "", 4);
  CASE_EXPECT_TRUE(app.get_discovery_node_by_id(4) == nullptr);
  CASE_EXPECT_TRUE(module->get_topology_info_set().count(4) == 0);
}

CASE_TEST(atapp_connector, delete_does_not_close_reentrant_replacement) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto module = app.get_service_discovery_module();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = module->create_discovery_watcher_callback_list_wrapper(context);
  watch_event(*watch, "/by_id/worker-2", R"({"id":2,"name":"worker","listen":["fail://localhost:1"]})", 1);
  const unsigned char data[] = "test";
  CASE_EXPECT_EQ(0,
                 app.send_message(std::string("worker"), 101, gsl::span<const unsigned char>{data, sizeof(data) - 1}));
  auto info = fixture.info;
  info.set_name("worker");
  auto replacement = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  replacement->copy_from(info, atapp::etcd_data_version{}, 0);
  atapp::atapp_endpoint::ptr_t created;
  auto restore = gsl::finally([&]() { app.set_evt_on_forward_response(nullptr); });
  app.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &, int32_t err) {
        CASE_EXPECT_EQ(2u, sender.id);
        CASE_EXPECT_EQ(EN_ATBUS_ERR_CLOSING, err);
        created = app.mutable_endpoint(replacement);
        return 0;
      });
  watch_event(*watch, "/by_id/worker-2", "", 2);
  CASE_EXPECT_TRUE(created != nullptr);
  CASE_EXPECT_EQ(created.get(), app.get_endpoint("worker"));
  CASE_EXPECT_EQ(created.get(), app.get_endpoint(info.id()));
}

CASE_TEST(atapp_connector, replacement_keeps_previous_identity_immutable) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = app.get_service_discovery_module()->create_discovery_watcher_callback_list_wrapper(context);
  watch_event(*watch, "/by_id/first-2", R"({"id":2,"name":"first"})", 1);
  watch_event(*watch, "/by_id/second-3", R"({"id":3,"name":"second"})", 2);
  auto saved = app.get_discovery_node_by_id(2);
  auto first = app.mutable_endpoint(saved);
  auto second = app.mutable_endpoint(app.get_discovery_node_by_id(3));
  CASE_EXPECT_TRUE(first && second);
  if (!first || !second) return;
  watch_event(*watch, "/by_id/second-2", R"({"id":2,"name":"second"})", 3);
  CASE_EXPECT_EQ("first", saved->get_discovery_info().name());
  CASE_EXPECT_TRUE(!app.get_discovery_node_by_name("first"));
  CASE_EXPECT_TRUE(!app.get_endpoint("first"));
  CASE_EXPECT_EQ(first.get(), app.get_endpoint("second"));
  CASE_EXPECT_EQ(second.get(), app.get_endpoint(3));
  app.remove_endpoint(2);
  atapp::atapp_endpoint::weak_ptr_t observer = first;
  first.reset();
  CASE_EXPECT_TRUE(observer.expired());
}

CASE_TEST(atapp_connector, old_revision_does_not_overwrite_new_instance) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto module = app.get_service_discovery_module();
  auto watch = module->create_discovery_watcher_callback_list_wrapper(context);
  auto topology = module->create_topology_watcher_callback_list_wrapper(context);
  auto current = R"({"id":2,"name":"worker","pid":21,"hostname":"active"})";
  watch_event(*watch, "/by_id/worker-2", current, 4);
  watch_event(*watch, "/by_name/worker-2", R"({"id":2,"name":"worker","pid":12})", 2);
  auto node = app.get_discovery_node_by_id(2);
  CASE_EXPECT_TRUE(node && node->get_discovery_info().pid() == 21);
  watch_event(*watch, "/by_name/worker-2", "", 3);
  CASE_EXPECT_TRUE(app.get_discovery_node_by_id(2) == node);
  watch_event(*topology, "/topology/worker-2", R"({"id":2,"name":"worker","pid":12})", 2);
  watch_event(*topology, "/topology/worker-2", current, 4);
  const auto &peers = module->get_topology_info_set();
  auto peer = peers.find(2);
  CASE_EXPECT_TRUE(peer != peers.end() && peer->second.info->pid() == 21 && peer->second.info->hostname() == "active");
  watch_event(*topology, "/topology/worker-2", "", 3);
  CASE_EXPECT_TRUE(peers.count(2) == 1);
  watch_event(*topology, "/topology/worker-2",
              R"({"id":2,"name":"worker","pid":21,"hostname":"active","identity":"next","version":"v2"})", 5);
  peer = peers.find(2);
  CASE_EXPECT_TRUE(peer != peers.end() && peer->second.info->identity() == "next" &&
                   peer->second.info->version() == "v2");
}

static void check_recreated_address(bool change_context) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto module = app.get_service_discovery_module();
  auto context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = module->create_discovery_watcher_callback_list_wrapper(context);
  watch_event(*watch, "/by_id/worker-2", R"({"id":2,"name":"worker","listen":["fail://localhost:1"]})", 1);
  auto saved = app.get_discovery_node_by_id(2);
  watch_event(*watch, "/by_id/worker-2", "", 2);
  if (change_context) {
    context = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
    watch = module->create_discovery_watcher_callback_list_wrapper(context);
  }
  watch_event(*watch, "/by_id/worker-2", R"({"id":2,"name":"worker","listen":["ready://localhost:2"]})",
              change_context ? 1 : 3);
  auto current = app.get_discovery_node_by_id(2);
  CASE_EXPECT_TRUE(saved && current && current != saved);
  const unsigned char data[] = "fresh";
  for (int32_t type : {101, 102}) {
    CASE_EXPECT_EQ(0, app.send_message(saved, type, gsl::span<const unsigned char>{data, sizeof(data) - 1}));
    auto *ep = app.get_endpoint(2);
    CASE_EXPECT_TRUE(ep && ep->get_discovery() == current);
  }
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101, 102}));
}

CASE_TEST(atapp_connector, retained_snapshot_uses_recreated_address) { check_recreated_address(false); }

CASE_TEST(atapp_connector, retained_snapshot_after_context_change_uses_registered_address) {
  check_recreated_address(true);
}

CASE_TEST(atapp_connector, retry_without_handle_does_not_redial_during_bind) { check_retry_during_bind(false); }

CASE_TEST(atapp_connector, subscribe_during_bind_preserves_reentry_guard) { check_retry_during_bind(true); }

#if !defined(NDEBUG)
CASE_TEST(atapp_connector, subscribed_nested_enqueue_without_outer_send) {
  struct waiting_connector : pending_test_connector {
    using pending_test_connector::pending_test_connector;

    int32_t on_start_connect(const atapp::etcd_discovery_node &, atapp::atapp_endpoint &endpoint,
                             const atbus::channel::channel_address_t &,
                             const atapp::atapp_connection_handle::ptr_t &handle) override {
      connection = handle;
      endpoint.request_pending_message_notification();
      const unsigned char data[] = "nested";
      CASE_EXPECT_EQ(
          0, get_owner()->send_message(endpoint.get_id(), 110, gsl::span<const unsigned char>{data, sizeof(data) - 1}));
      CASE_EXPECT_TRUE(queue_sizes.empty());
      return 0;
    }

    void on_pending_messages_changed(atapp::atapp_endpoint &endpoint) override {
      pending_test_connector::on_pending_messages_changed(endpoint);
      if (endpoint.get_pending_message_count() != 0) connection->set_ready();
    }
  };

  pending_test_apps fixture;
  const bool initialized = fixture.init<waiting_connector>("ready://localhost:1");
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  auto &app = fixture.app;
  auto ep = app.mutable_endpoint(fixture.discovery);
  CASE_EXPECT_TRUE(ep != nullptr && ep->has_connection_handle());
  if (!ep) return;
  atapp::test_access::set_sys_now(app.get_next_tick_time());
  app.tick();
  CASE_EXPECT_TRUE(fixture.connector->queue_sizes == std::vector<size_t>({1, 0}));
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({110}));
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
}

CASE_TEST(atapp_connector, nested_tick_during_manual_retry_preserves_timeout_and_gc) {
  struct reentrant_connector : pending_test_connector {
    using pending_test_connector::pending_test_connector;

    void on_pending_messages_changed(atapp::atapp_endpoint &endpoint) override {
      if (endpoint.get_pending_message_count() != 0) return;
      connection->set_unready();
      const unsigned char data[] = "nested";
      CASE_EXPECT_EQ(
          0, get_owner()->send_message(endpoint.get_id(), 202, gsl::span<const unsigned char>{data, sizeof(data) - 1}));
      connection->close();
      // Consume the scheduled wake while the outer retry is still notifying the connector.
      atapp::test_access::set_sys_now(get_owner()->get_next_tick_time());
      get_owner()->tick();
    }
  };

  pending_test_apps fixture;
  const bool initialized = fixture.init<reentrant_connector>("ready://localhost:1");
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto &connector = *fixture.connector;
  auto ep = app.mutable_endpoint(fixture.discovery);
  CASE_EXPECT_TRUE(ep && connector.connection);
  if (!ep || !connector.connection) return;
  int timeouts = 0;
  auto restore = gsl::finally([&]() {
    app.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  app.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &, const atapp::app::message_t &msg, int32_t err) {
        CASE_EXPECT_EQ(202, msg.type);
        CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, err);
        ++timeouts;
        return 0;
      });

  connector.connection->set_unready();
  const unsigned char data[] = "first";
  CASE_EXPECT_EQ(0, app.send_message(ep->get_id(), 201, gsl::span<const unsigned char>{data, sizeof(data) - 1}));
  connector.connection->set_ready();
  CASE_EXPECT_EQ(1, ep->retry_pending_messages(app.get_last_tick_time()));
  CASE_EXPECT_TRUE(connector.sent == std::vector<int32_t>({201}));
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(0, timeouts);
  if (ep->get_pending_message_count() != 1) return;

  atapp::test_access::set_sys_now(ep->get_next_pending_message_timeout());
  app.tick();
  CASE_EXPECT_EQ(1, timeouts);
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  atapp::test_access::set_sys_now(ep->get_gc_timepoint());
  atapp::atapp_endpoint::weak_ptr_t observer = ep;
  ep.reset();
  app.tick();
  CASE_EXPECT_TRUE(observer.expired());
  CASE_EXPECT_EQ(1, timeouts);
}
#endif

CASE_TEST(atapp_connector, rebind_preserves_ready_connection_and_releases_old_endpoint) {
  pending_test_apps fixture;
  const bool initialized = fixture.init("ready://localhost:1");
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto old = app.mutable_endpoint(fixture.discovery);
  auto handle = fixture.connector->connection;
  CASE_EXPECT_TRUE(old && handle && handle->is_ready());
  if (!old || !handle) return;
  auto target = atapp::atapp_endpoint::create(app);
  target->add_connection_handle(*handle);
  CASE_EXPECT_FALSE(old->has_connection_handle());
  CASE_EXPECT_EQ(target.get(), handle->get_endpoint());
  CASE_EXPECT_EQ(fixture.connector.get(), handle->get_connector());
  CASE_EXPECT_EQ(handle.get(), target->get_ready_connection_handle());
  CASE_EXPECT_FALSE(handle->is_closing());
  app.remove_endpoint(old);
  const unsigned char data[] = "rebound";
  uint64_t seq = 0;
  CASE_EXPECT_EQ(
      0, target->push_forward_message(201, seq, gsl::span<const unsigned char>{data, sizeof(data) - 1}, nullptr));
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({201}));
  target->remove_connection_handle(*handle);
  CASE_EXPECT_TRUE(handle->is_closing());
  target->add_connection_handle(*handle);
  CASE_EXPECT_FALSE(target->has_connection_handle());
  CASE_EXPECT_TRUE(handle->get_endpoint() == nullptr);
}

CASE_TEST(atapp_connector, forward_callbacks_borrow_sender) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  atapp::atapp_endpoint::weak_ptr_t observer;
  atapp::app::message_sender_t source;
  int callbacks = 0;
  auto check = [&](atapp::app &owner, const atapp::app::message_sender_t &sender, const atapp::app::message_t &) {
    ++callbacks;
    CASE_EXPECT_TRUE(&sender == &source);
    const std::string name(sender.name.data(), sender.name.size());
    auto remote = observer.lock();
    CASE_EXPECT_TRUE(remote && remote.get() == sender.remote);
    if (!remote) return 0;
    auto renamed = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    auto info = fixture.info;
    info.set_name("renamed-during-callback");
    renamed->copy_from(info, atapp::etcd_data_version(), 0);
    fixture.discovery.reset();
    owner.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, renamed);
    CASE_EXPECT_EQ(info.name(), remote->get_name());
    fixture.discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    fixture.discovery->copy_from(fixture.info, atapp::etcd_data_version(), 0);
    owner.remove_endpoint(sender.id);
    CASE_EXPECT_FALSE(observer.expired());
    CASE_EXPECT_EQ(fixture.info.id(), remote->get_id());
    CASE_EXPECT_EQ(fixture.info.name(), name);
    remote.reset();
    CASE_EXPECT_TRUE(observer.expired());
    return 0;
  };
  app.set_evt_on_forward_request(check);
  app.set_evt_on_forward_response([&](atapp::app &owner, const atapp::app::message_sender_t &sender,
                                      const atapp::app::message_t &msg, int32_t) { return check(owner, sender, msg); });
  auto restore = gsl::finally([&]() {
    app.set_evt_on_forward_request(nullptr);
    app.set_evt_on_forward_response(nullptr);
  });
  for (bool response : {false, true}) {
    observer = app.mutable_endpoint(fixture.discovery);
    source.id = fixture.info.id();
    source.remote = app.get_endpoint(source.id);
    CASE_EXPECT_TRUE(source.remote != nullptr);
    if (source.remote == nullptr) return;
    source.name = source.remote->get_name();
    atapp::app::message_t msg;
    if (response) {
      app.trigger_event_on_forward_response(source, msg, EN_ATBUS_ERR_CLOSING);
    } else {
      app.trigger_event_on_forward_request(source, msg);
    }
    CASE_EXPECT_TRUE(observer.expired());
  }
  CASE_EXPECT_EQ(2, callbacks);
}

CASE_TEST(atapp_connector, close_callback_releases_another_bound_handle) {
  struct closing_connector : pending_test_connector {
    using pending_test_connector::pending_test_connector;
    atapp::atapp_connection_handle::ptr_t extra;
    int closed = 0;
    int32_t on_close_connection(atapp::atapp_connection_handle &) override {
      ++closed;
      extra.reset();
      connection.reset();
      return 0;
    }
  };
  pending_test_apps fixture;
  const bool initialized = fixture.init<closing_connector>("ready://localhost:1");
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto connector = std::static_pointer_cast<closing_connector>(fixture.connector);
  auto ep = fixture.app.mutable_endpoint(fixture.discovery);
  CASE_EXPECT_TRUE(ep && connector->connection);
  if (!ep || !connector->connection) return;
  // Both handles invoke the same callback, regardless of the endpoint's iteration order.
  connector->extra = std::move(connector->connection);
  auto other = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto info = fixture.info;
  info.set_id(info.id() + 1);
  info.set_name("other");
  other->copy_from(info, atapp::etcd_data_version(), 0);
  auto other_ep = fixture.app.mutable_endpoint(other);
  CASE_EXPECT_TRUE(other_ep && connector->connection);
  if (!other_ep || !connector->connection) return;
  ep->add_connection_handle(*connector->connection);
  fixture.app.remove_endpoint(ep);
  CASE_EXPECT_EQ(2, connector->closed);
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  CASE_EXPECT_FALSE(other_ep->has_connection_handle());
  CASE_EXPECT_TRUE(!connector->connection && !connector->extra);
}

CASE_TEST(atapp_connector, pending_notifications_follow_bound_connectors) {
  pending_test_apps fixture;
  const bool initialized = fixture.init("ready://localhost:1");
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto ep = fixture.app.mutable_endpoint(fixture.discovery);
  auto &connector = *fixture.connector;
  CASE_EXPECT_TRUE(ep != nullptr && connector.connection != nullptr);
  if (ep == nullptr || connector.connection == nullptr) return;
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  auto send = [&](int32_t type) { return fixture.app.send_message(ep->get_id(), type, data); };
  CASE_EXPECT_EQ(0, send(200));
  CASE_EXPECT_TRUE(connector.queue_sizes.empty());
  connector.connection->set_unready();
  CASE_EXPECT_EQ(0, send(201));
  CASE_EXPECT_EQ(0, send(202));
  CASE_EXPECT_TRUE(connector.queue_sizes == std::vector<size_t>({1}));

  atapp::atapp_connection_handle extra;
  ep->add_connection_handle(extra);
#if !defined(LIBATAPP_MACRO_API_DLL) || !LIBATAPP_MACRO_API_DLL
  // Only static builds can bind extra connectors through the library's internal helper.
  pending_test_connector other(fixture.app);
  atapp::atapp_connection_handle other_handle;
  atapp::atapp_connector_bind_helper::bind(extra, connector);
  atapp::atapp_connector_bind_helper::bind(other_handle, other);
  ep->add_connection_handle(other_handle);
#endif
  connector.close_on_notification = &extra;
  ep->request_pending_message_notification();
  CASE_EXPECT_EQ(0, send(203));
  connector.close_on_notification = nullptr;
  CASE_EXPECT_TRUE(extra.get_endpoint() == nullptr);
  CASE_EXPECT_EQ(0, send(204));
  CASE_EXPECT_TRUE(connector.queue_sizes == std::vector<size_t>({1, 3}));
  connector.connection->set_ready();
  CASE_EXPECT_EQ(1, ep->retry_pending_messages(fixture.app.get_last_tick_time(), 1));
  CASE_EXPECT_TRUE(connector.queue_sizes == std::vector<size_t>({1, 3}));
  CASE_EXPECT_EQ(3, ep->retry_pending_messages(fixture.app.get_last_tick_time()));
  CASE_EXPECT_EQ(0, ep->retry_pending_messages(fixture.app.get_last_tick_time()));
  CASE_EXPECT_TRUE(connector.queue_sizes == std::vector<size_t>({1, 3, 0}));
  CASE_EXPECT_TRUE(connector.sent == std::vector<int32_t>({200, 201, 202, 203, 204}));
#if !defined(LIBATAPP_MACRO_API_DLL) || !LIBATAPP_MACRO_API_DLL
  CASE_EXPECT_TRUE(other.queue_sizes == std::vector<size_t>({3, 0}));
#endif
}

CASE_TEST(atapp_connector, reentrant_enqueue_during_failed_send_notifies_once) {
  pending_test_apps fixture;
  const bool initialized = fixture.init("ready://localhost:1");
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto ep = fixture.app.mutable_endpoint(fixture.discovery);
  auto &connector = *fixture.connector;
  CASE_EXPECT_TRUE(ep && connector.connection);
  if (!ep || !connector.connection) return;
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  connector.on_send = [&]() {
    connector.connection->set_unready();
    CASE_EXPECT_EQ(0, fixture.app.send_message(ep->get_id(), 202, data));
    return EN_ATBUS_ERR_ATNODE_NO_CONNECTION;
  };
  CASE_EXPECT_EQ(0, fixture.app.send_message(ep->get_id(), 201, data));
  connector.on_send = nullptr;
  CASE_EXPECT_EQ(2u, ep->get_pending_message_count());
  CASE_EXPECT_TRUE(connector.queue_sizes == std::vector<size_t>({1}));
  connector.connection->set_ready();
  CASE_EXPECT_EQ(2, ep->retry_pending_messages(fixture.app.get_last_tick_time()));
  // 202 was queued before the failed attempt at 201 returned.
  CASE_EXPECT_TRUE(connector.sent == std::vector<int32_t>({201, 202, 201}));
  CASE_EXPECT_TRUE(connector.queue_sizes == std::vector<size_t>({1, 0}));
}

CASE_TEST(atapp_connector, nested_retry_notifies_empty_once) {
  pending_test_apps fixture;
  const bool initialized = fixture.init("ready://localhost:1");
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto ep = app.mutable_endpoint(fixture.discovery);
  auto &connector = *fixture.connector;
  CASE_EXPECT_TRUE(ep && connector.connection);
  if (!ep || !connector.connection) return;
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  connector.connection->set_unready();
  CASE_EXPECT_EQ(0, app.send_message(ep->get_id(), 201, data));
  CASE_EXPECT_EQ(0, app.send_message(ep->get_id(), 202, data));
  connector.connection->set_ready();
  connector.on_send = [&]() {
    if (connector.sent.size() == 1) CASE_EXPECT_EQ(0, ep->retry_pending_messages(app.get_last_tick_time()));
    return 0;
  };
  CASE_EXPECT_EQ(2, ep->retry_pending_messages(app.get_last_tick_time()));
  connector.on_send = nullptr;
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_TRUE(connector.sent == std::vector<int32_t>({201, 202}));
  CASE_EXPECT_TRUE(connector.queue_sizes == std::vector<size_t>({1, 0}));
}

CASE_TEST(atapp_connector, stale_discovery_cannot_undo_rename) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto &registry = app.get_service_discovery_module()->get_global_discovery();
  auto info = fixture.info;
  atapp::etcd_data_version version;
  version.create_revision = 1;
  auto publish = [&]() {
    auto node = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
    ++version.version;
    ++version.modify_revision;
    node->copy_from(info, version, 0);
    registry.add_node(node);
    app.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, node);
    return node;
  };
  auto saved = publish();
  auto ep = app.mutable_endpoint(saved);
  CASE_EXPECT_TRUE(ep != nullptr && !ep->has_connection_handle());
  if (!ep) return;
  info.set_name("renamed");
  info.set_listen(0, "ready://localhost:2");
  auto current = publish();
  const unsigned char payload[] = "work";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(saved, 101, data));
  CASE_EXPECT_TRUE(ep->get_discovery() == current);
  CASE_EXPECT_EQ(ep.get(), app.get_endpoint("renamed"));
  CASE_EXPECT_TRUE(app.get_endpoint(fixture.info.name()) == nullptr);
  CASE_EXPECT_EQ(EN_ATBUS_ERR_ATNODE_NOT_FOUND, app.send_message(fixture.info.name(), 102, data));

  // Reuse the old name for another ID, then recreate the original endpoint from the stale snapshot.
  app.remove_endpoint(fixture.info.id());
  info = fixture.info;
  info.set_id(0x903);
  auto other = app.mutable_endpoint(publish());
  CASE_EXPECT_TRUE(other != nullptr);
  CASE_EXPECT_EQ(0, app.send_message(saved, 103, data));
  auto *recreated = app.get_endpoint(fixture.info.id());
  CASE_EXPECT_TRUE(recreated != nullptr && recreated->get_discovery() == current);
  CASE_EXPECT_EQ(recreated, app.get_endpoint("renamed"));
  CASE_EXPECT_EQ(other.get(), app.get_endpoint(fixture.info.name()));
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101, 103}));
}

CASE_TEST(atapp_connector, reconnect_old_id_preserves_replacement_name) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto &registry = app.get_service_discovery_module()->get_global_discovery();
  registry.add_node(fixture.discovery);
  auto old = app.mutable_endpoint(fixture.discovery);
  CASE_EXPECT_TRUE(old != nullptr && !old->has_connection_handle());
  if (old == nullptr) return;

  auto info = fixture.info;
  info.set_id(0x903);
  info.set_listen(0, "ready://localhost:2");
  auto replacement = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  replacement->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  registry.add_node(replacement);
  app.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, replacement);
  const unsigned char payload[] = "work";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(replacement, 101, data));
  auto *current = app.get_endpoint(info.id());
  CASE_EXPECT_TRUE(current != nullptr && current != old.get());
  CASE_EXPECT_EQ(current, app.get_endpoint(info.name()));

#if !defined(NDEBUG)
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  atapp::test_access::set_sys_now(atapp::app::get_sys_now() + app.get_configure_timer_interval());
  app.tick();
#endif
  CASE_EXPECT_EQ(0, app.send_message(fixture.info.id(), 102, data));
  CASE_EXPECT_EQ(current, app.get_endpoint(info.name()));
  CASE_EXPECT_EQ(0, app.send_message(info.name(), 103, data));
  CASE_EXPECT_EQ(1u, old->get_pending_message_count());
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101, 103}));

  // An explicit PUT can transfer the name back to the old ID.
  registry.add_node(fixture.discovery);
  app.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, fixture.discovery);
  CASE_EXPECT_EQ(old.get(), app.get_endpoint(info.name()));
}

#if !defined(NDEBUG)
CASE_TEST(atapp_connector, stale_discovery_after_gc_preserves_replacement_name) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  auto &app = fixture.app;
  auto &registry = app.get_service_discovery_module()->get_global_discovery();
  registry.add_node(fixture.discovery);
  const unsigned char payload[] = "work";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(fixture.discovery, 100, data));
  auto *old = app.get_endpoint(fixture.info.id());
  CASE_EXPECT_TRUE(old != nullptr);
  if (old == nullptr) return;
  const auto gc = old->get_gc_timepoint();
  auto info = fixture.info;
  info.set_id(0x903);
  info.set_listen(0, "ready://localhost:2");
  auto replacement = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  replacement->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  registry.add_node(replacement);
  app.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, replacement);
  CASE_EXPECT_EQ(0, app.send_message(replacement, 101, data));
  atapp::test_access::set_sys_now(gc);
  app.tick();
  CASE_EXPECT_TRUE(app.get_endpoint(fixture.info.id()) == nullptr);
  CASE_EXPECT_TRUE(registry.get_node_by_name(info.name()) == replacement);

  // A retained discovery snapshot may address the old ID, but cannot transfer the name back.
  CASE_EXPECT_EQ(0, app.send_message(fixture.discovery, 102, data));
  CASE_EXPECT_EQ(0, app.send_message(info.name(), 103, data));
  CASE_EXPECT_EQ(app.get_endpoint(info.id()), app.get_endpoint(info.name()));
  auto *recreated = app.get_endpoint(fixture.info.id());
  CASE_EXPECT_TRUE(recreated != nullptr && recreated->get_pending_message_count() == 1);
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101, 103}));
}
#endif

CASE_TEST(atapp_connector, rejected_connect_releases_handle_before_fallback) {
  struct fallback_connector : pending_test_connector {
    using pending_test_connector::pending_test_connector;
    atapp::atapp_connection_handle::ptr_t rejected;
    int closed = 0;
    bool close_during_connect = false;

    int32_t on_start_connect(const atapp::etcd_discovery_node &, atapp::atapp_endpoint &,
                             const atbus::channel::channel_address_t &,
                             const atapp::atapp_connection_handle::ptr_t &handle) override {
      if (++attempts == 1) {
        rejected = handle;
        handle->set_on_destroy([](atapp::atapp_connection_handle &) {});
        if (close_during_connect) handle->close();
        return close_during_connect ? 0 : -1;
      }
      CASE_EXPECT_TRUE(!rejected && !handle->is_closing() && !handle->is_ready());
      CASE_EXPECT_TRUE(handle->get_on_destroy() == nullptr);
      connection = handle;
      connection->set_ready();
      return 0;
    }

    int32_t on_close_connection(atapp::atapp_connection_handle &handle) override {
      if (rejected.get() == &handle) {
        ++closed;
        CASE_EXPECT_TRUE(handle.get_on_destroy() != nullptr);
        handle.reset_on_destroy();
        rejected.reset();
      }
      return 0;
    }
  };

  for (bool close : {false, true}) {
    pending_test_apps fixture;
    const bool initialized = fixture.init<fallback_connector>("ready://localhost:1");
    CASE_EXPECT_TRUE(initialized);
    if (!initialized) return;
    auto &connector = static_cast<fallback_connector &>(*fixture.connector);
    connector.close_during_connect = close;
    fixture.info.add_listen("ready://localhost:2");
    fixture.discovery->copy_from(fixture.info, atapp::etcd_data_version{}, 0);
    auto ep = fixture.app.mutable_endpoint(fixture.discovery);
    CASE_EXPECT_TRUE(ep && ep->get_ready_connection_handle() != nullptr);
    CASE_EXPECT_EQ(2, connector.attempts);
    CASE_EXPECT_EQ(1, connector.closed);
    CASE_EXPECT_TRUE(!connector.rejected);
    fixture.app.remove_endpoint(fixture.info.id());
  }
}

CASE_TEST(atapp_connector, protocol_fallback_reuses_released_handle) {
  enum class handoff { declined, released, still_owned };
  struct rejecting_connector : atapp::atapp_connector_impl {
    rejecting_connector(atapp::app &owner, handoff mode) : atapp_connector_impl(owner), mode_(mode) {
      register_protocol("reject");
    }

    uint32_t get_address_type(const atbus::channel::channel_address_t &) const noexcept override {
      return static_cast<uint32_t>(address_type_t::kDuplex);
    }

    int32_t on_start_connect(const atapp::etcd_discovery_node &, atapp::atapp_endpoint &,
                             const atbus::channel::channel_address_t &,
                             const atapp::atapp_connection_handle::ptr_t &handle) override {
      observed = handle;
      if (mode_ != handoff::declined) connection = handle;
      handle->set_private_data_u64(42);
      handle->set_ready();
      handle->set_on_destroy([this](atapp::atapp_connection_handle &) {
        CASE_EXPECT_TRUE(observed.expired());
        ++destroyed;
      });
      return -1;
    }

    int32_t on_close_connection(atapp::atapp_connection_handle &handle) override {
      CASE_EXPECT_TRUE(handle.is_closing() && connection.get() == &handle);
      CASE_EXPECT_EQ(42u, handle.get_private_data_u64());
      ++closed;
      if (mode_ == handoff::released) connection.reset();
      return 0;
    }

    atapp::atapp_connection_handle::weak_ptr_t observed;
    atapp::atapp_connection_handle::ptr_t connection;
    handoff mode_;
    int closed = 0;
    int destroyed = 0;
  };

  for (auto mode : {handoff::declined, handoff::released, handoff::still_owned}) {
    pending_test_apps fixture;
    const bool initialized = fixture.init("reject://localhost:1");
    CASE_EXPECT_TRUE(initialized);
    if (!initialized) return;
    auto rejected = fixture.app.add_connector<rejecting_connector>(mode);
    fixture.info.add_listen("ready://localhost:2");
    fixture.discovery->copy_from(fixture.info, atapp::etcd_data_version{}, 0);
    auto ep = fixture.app.mutable_endpoint(fixture.discovery);
    auto &accepted = fixture.connector->connection;
    CASE_EXPECT_EQ(mode == handoff::declined ? 0 : 1, rejected->closed);
    CASE_EXPECT_EQ(0, rejected->destroyed);
    if (mode == handoff::still_owned) {
      CASE_EXPECT_TRUE(ep && !ep->has_connection_handle());
      CASE_EXPECT_EQ(0, fixture.connector->attempts);
      rejected->connection.reset();
      CASE_EXPECT_EQ(1, rejected->destroyed);
      continue;
    }
    CASE_EXPECT_TRUE(ep && accepted && ep->get_ready_connection_handle() == accepted.get());
    if (!ep || !accepted) return;
    CASE_EXPECT_TRUE(rejected->observed.lock() == accepted);
    CASE_EXPECT_EQ(0u, accepted->get_private_data_u64());
    CASE_EXPECT_TRUE(accepted->get_on_destroy() && accepted->get_connector() == fixture.connector.get());
    fixture.app.remove_endpoint(ep);
    CASE_EXPECT_EQ(0, rejected->destroyed);
    accepted.reset();
    CASE_EXPECT_EQ(1, rejected->destroyed);
    CASE_EXPECT_TRUE(rejected->observed.expired());
  }
}

CASE_TEST(atapp_connector, remove_by_pointer_keeps_endpoint_alive_during_cancel) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto ep = app.mutable_endpoint(fixture.discovery);
  atapp::atapp_endpoint::weak_ptr_t observer = ep;
  const unsigned char payload[] = "pending";
  CASE_EXPECT_EQ(
      0, app.send_message(fixture.info.id(), 101, gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
  int callbacks = 0;
  auto restore = gsl::finally([&]() { app.set_evt_on_forward_response(nullptr); });
  app.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &, int32_t err) {
        CASE_EXPECT_EQ(ep.get(), sender.remote);
        CASE_EXPECT_EQ(EN_ATBUS_ERR_CLOSING, err);
        CASE_EXPECT_GT(ep.use_count(), 1);
        if (ep.use_count() > 1) ep.reset();
        CASE_EXPECT_FALSE(observer.expired());
        ++callbacks;
        return 0;
      });
  app.remove_endpoint(ep);
  CASE_EXPECT_EQ(1, callbacks);
  CASE_EXPECT_TRUE(observer.expired());
}

CASE_TEST(atapp_connector, conflicting_context_cannot_replace_registered_id_or_name) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto module = app.get_service_discovery_module();
  auto first = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto second = std::make_shared<atapp::service_discovery_module::service_discovery_cluster_context>();
  auto watch = module->create_discovery_watcher_callback_list_wrapper(first);
  auto other = module->create_discovery_watcher_callback_list_wrapper(second);
  watch_event(*watch, "/by_id/worker-2", R"({"id":2,"name":"worker"})", 1);
  auto original = app.get_discovery_node_by_id(2);
  watch_event(*other, "/by_id/worker-3", R"({"id":3,"name":"worker"})", 4);
  watch_event(*other, "/by_id/backup-2", R"({"id":2,"name":"backup"})", 5);
  CASE_EXPECT_TRUE(original && app.get_discovery_node_by_id(2) == original);
  CASE_EXPECT_TRUE(app.get_discovery_node_by_name("worker") == original);
  CASE_EXPECT_TRUE(!app.get_discovery_node_by_id(3));
  CASE_EXPECT_TRUE(!app.get_discovery_node_by_name("backup"));
}

CASE_TEST(atapp_connector, remove_endpoint_during_start_connect) {
  struct removing_connector : pending_test_connector {
    explicit removing_connector(atapp::app &owner) : pending_test_connector(owner) { register_protocol("close"); }

    int32_t on_start_connect(const atapp::etcd_discovery_node &discovery, atapp::atapp_endpoint &endpoint,
                             const atbus::channel::channel_address_t &addr,
                             const atapp::atapp_connection_handle::ptr_t &handle) override {
      const auto result = pending_test_connector::on_start_connect(discovery, endpoint, addr, handle);
      if (addr.scheme == "close") {
        connection = handle;
        handle->set_private_data_u64(endpoint.get_id());
      } else {
        get_owner()->remove_endpoint(endpoint.get_id());
      }
      return result;
    }

    int32_t on_close_connection(atapp::atapp_connection_handle &handle) override {
      CASE_EXPECT_TRUE(handle.is_closing());
      CASE_EXPECT_TRUE(handle.get_endpoint() == nullptr);
      if (handle.get_private_data_u64() != 0) get_owner()->remove_endpoint(handle.get_private_data_u64());
      connection.reset();
      return 0;
    }
  };

  for (const char *address : {"ready://localhost:1", "fail://localhost:1", "close://localhost:1"}) {
    pending_test_apps fixture;
    const bool initialized = fixture.init<removing_connector>(address);
    CASE_EXPECT_TRUE(initialized);
    if (!initialized) return;
    auto &app = fixture.app;
    fixture.info.add_listen("ready://localhost:2");
    fixture.discovery->copy_from(fixture.info, atapp::etcd_discovery_node::node_version(), 0);
    int responses = 0;
    auto restore = gsl::finally([&]() { app.set_evt_on_forward_response(nullptr); });
    app.set_evt_on_forward_response(
        [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg, int32_t err) {
          CASE_EXPECT_EQ(EN_ATBUS_ERR_CLOSING, err);
          CASE_EXPECT_EQ(fixture.info.id(), sender.id);
          CASE_EXPECT_EQ(201, msg.type);
          ++responses;
          return 0;
        });
    const unsigned char payload[] = "cancel";
    CASE_EXPECT_EQ(
        EN_ATBUS_ERR_CLOSING,
        app.send_message(fixture.discovery, 201, gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
    CASE_EXPECT_EQ(1, fixture.connector->attempts);
    CASE_EXPECT_TRUE(fixture.connector->sent.empty());
    CASE_EXPECT_TRUE(fixture.connector->connection == nullptr);
    CASE_EXPECT_TRUE(app.get_endpoint(fixture.info.id()) == nullptr);
    CASE_EXPECT_TRUE(app.get_endpoint(fixture.info.name()) == nullptr);
    CASE_EXPECT_EQ(1, responses);
  }
}

CASE_TEST(atapp_connector, immediate_send_removes_endpoint) {
  pending_test_apps fixture;
  const bool initialized = fixture.init("ready://localhost:1");
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto ep = app.mutable_endpoint(fixture.discovery);
  CASE_EXPECT_TRUE(ep && ep->get_ready_connection_handle());
  if (!ep || !ep->get_ready_connection_handle()) return;
  atapp::atapp_endpoint::weak_ptr_t observer = ep;
  ep.reset();
  const unsigned char payload[] = "direct";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  fixture.connector->on_send = [&]() {
    app.remove_endpoint(fixture.info.id());
    CASE_EXPECT_FALSE(observer.expired());
    return 0;
  };
  CASE_EXPECT_EQ(0, app.send_message(fixture.info.id(), 201, data));
  CASE_EXPECT_TRUE(observer.expired());

  // Keep a reference to check that a retryable error never requeues on the removed endpoint.
  ep = app.mutable_endpoint(fixture.discovery);
  CASE_EXPECT_TRUE(ep && ep->get_ready_connection_handle());
  if (!ep || !ep->get_ready_connection_handle()) return;
  int responses = 0;
  auto restore = gsl::finally([&]() { app.set_evt_on_forward_response(nullptr); });
  app.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg, int32_t err) {
        CASE_EXPECT_EQ(ep.get(), sender.remote);
        CASE_EXPECT_EQ(202, msg.type);
        CASE_EXPECT_EQ(EN_ATBUS_ERR_CLOSING, err);
        ++responses;
        return 0;
      });
  fixture.connector->on_send = [&]() {
    app.remove_endpoint(fixture.info.name());
    return EN_ATBUS_ERR_ATNODE_NO_CONNECTION;
  };
  CASE_EXPECT_EQ(EN_ATBUS_ERR_CLOSING, app.send_message(fixture.info.name(), 202, data));
  CASE_EXPECT_TRUE(app.get_endpoint(fixture.info.id()) == nullptr);
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(1, responses);
}

CASE_TEST(atapp_connector, send_callback_releases_handle_during_retry) {
  pending_test_apps fixture;
  const bool initialized = fixture.init("ready://localhost:1");
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto ep = app.mutable_endpoint(fixture.discovery);
  auto &connector = *fixture.connector;
  CASE_EXPECT_TRUE(ep && connector.connection);
  if (!ep || !connector.connection) return;
  connector.connection->set_unready();
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(ep->get_id(), 201, data));
  CASE_EXPECT_EQ(0, app.send_message(ep->get_id(), 202, data));
  std::vector<int32_t> failed;
  auto restore = gsl::finally([&]() { app.set_evt_on_forward_response(nullptr); });
  app.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg, int32_t err) {
        CASE_EXPECT_EQ(EN_ATBUS_ERR_CLOSING, err);
        CASE_EXPECT_EQ(ep.get(), sender.remote);
        failed.push_back(msg.type);
        return 0;
      });
  connector.on_send = [&]() {
    connector.connection.reset();
    return EN_ATBUS_ERR_CLOSING;
  };
  connector.connection->set_ready();
  CASE_EXPECT_EQ(1, ep->retry_pending_messages(app.get_last_tick_time()));
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_TRUE(failed == std::vector<int32_t>({201}));
  connector.on_send = nullptr;
  CASE_EXPECT_EQ(0, app.send_message(ep->get_id(), 203, data));
  CASE_EXPECT_EQ(2, ep->retry_pending_messages(app.get_last_tick_time()));
  CASE_EXPECT_TRUE(connector.sent == std::vector<int32_t>({201, 202, 203}));
  CASE_EXPECT_EQ(1u, failed.size());
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
}

CASE_TEST(atapp_connector, timeout_callback_removes_endpoint_once) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  auto ep = app.mutable_endpoint(fixture.discovery);
  CASE_EXPECT_TRUE(ep != nullptr);
  if (!ep) return;
  uint64_t first = 750, second = 751;
  CASE_EXPECT_EQ(0, app.send_message(fixture.info.id(), 201, data, &first));
  CASE_EXPECT_EQ(0, app.send_message(fixture.info.id(), 202, data, &second));
  std::vector<uint64_t> sequences;
  auto restore = gsl::finally([&]() { app.set_evt_on_forward_response(nullptr); });
  app.set_evt_on_forward_response([&](atapp::app &owner, const atapp::app::message_sender_t &sender,
                                      const atapp::app::message_t &msg, int32_t err) {
    sequences.push_back(msg.message_sequence);
    CASE_EXPECT_EQ(ep.get(), sender.remote);
    if (msg.message_sequence == first) {
      CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, err);
      CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
      CASE_EXPECT_EQ(data.size(), ep->get_pending_message_size());
      owner.remove_endpoint(sender.id);
    } else {
      CASE_EXPECT_EQ(second, msg.message_sequence);
      CASE_EXPECT_EQ(EN_ATBUS_ERR_CLOSING, err);
    }
    CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
    CASE_EXPECT_EQ(0u, ep->get_pending_message_size());
    CASE_EXPECT_EQ("pending", std::string(reinterpret_cast<const char *>(msg.data.data()), msg.data.size()));
    return 0;
  });
  const auto deadline = ep->get_next_pending_message_timeout();
  CASE_EXPECT_EQ(1, ep->retry_pending_messages(deadline));
  CASE_EXPECT_EQ(2u, sequences.size());
  if (sequences.size() == 2u) {
    CASE_EXPECT_EQ(first, sequences[0]);
    CASE_EXPECT_EQ(second, sequences[1]);
  }
  CASE_EXPECT_TRUE(app.get_endpoint(fixture.info.id()) == nullptr);
  CASE_EXPECT_EQ(0, ep->retry_pending_messages(deadline));
}

CASE_TEST(atapp_connector, successful_binding_consumes_retry_before_reentrant_close) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  auto &app = fixture.app;
  auto &connector = *fixture.connector;
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(fixture.discovery, 201, data));
  fixture.info.set_listen(0, "ready://localhost:2");
  fixture.discovery->copy_from(fixture.info, atapp::etcd_data_version(), 0);
  app.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, fixture.discovery);
  // A new send binds the handle before the scheduled retry. Closing it must not replay the old request.
  CASE_EXPECT_EQ(0, app.send_message(fixture.info.id(), 202, data));
  auto *ep = app.get_endpoint(fixture.info.id());
  auto bound = connector.connection;
  CASE_EXPECT_TRUE(ep != nullptr && bound && bound->get_endpoint() == ep);
  if (ep == nullptr || !bound) {
    return;
  }
  connector.on_send = [bound] {
    bound->close();
    return 0;
  };
  CASE_EXPECT_EQ(1, ep->retry_pending_messages(app.get_last_tick_time()));
  connector.on_send = nullptr;
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  CASE_EXPECT_EQ(2, connector.attempts);
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());

  // A rejected bind of the closed handle must leave the fresh request intact.
  app.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, fixture.discovery);
  ep->add_connection_handle(*bound);
  CASE_EXPECT_EQ(1, ep->retry_pending_messages(app.get_last_tick_time()));
  CASE_EXPECT_EQ(3, connector.attempts);
  CASE_EXPECT_TRUE(connector.sent == std::vector<int32_t>({201, 202}));
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
}

CASE_TEST(atapp_connector, rebind_consumes_retry_even_before_handle_is_ready) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  auto &app = fixture.app;
  const unsigned char payload[] = "pending";
  CASE_EXPECT_EQ(
      0, app.send_message(fixture.discovery, 201, gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
  auto *ep = app.get_endpoint(fixture.info.id());
  app.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, fixture.discovery);
  auto other = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  auto info = fixture.info;
  info.set_id(info.id() + 1);
  info.set_name("other");
  info.set_listen(0, "ready://localhost:2");
  other->copy_from(info, atapp::etcd_data_version(), 0);
  auto source = app.mutable_endpoint(other);
  auto handle = fixture.connector->connection;
  CASE_EXPECT_TRUE(ep != nullptr && source && handle);
  if (ep == nullptr || !source || !handle) {
    return;
  }
  handle->set_unready();
  ep->add_connection_handle(*handle);
  CASE_EXPECT_EQ(ep, handle->get_endpoint());
  source->add_connection_handle(*handle);
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  CASE_EXPECT_EQ(0, ep->retry_pending_messages(app.get_last_tick_time()));
  CASE_EXPECT_EQ(2, fixture.connector->attempts);

  // A second handle may outlive the rebound one. Removing it cannot restore the consumed request.
  app.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, fixture.discovery);
  ep->add_connection_handle(*handle);
  atapp::atapp_connection_handle extra;
  ep->add_connection_handle(extra);
  source->add_connection_handle(*handle);
  CASE_EXPECT_TRUE(ep->has_connection_handle());
  ep->remove_connection_handle(extra);
  CASE_EXPECT_FALSE(ep->has_connection_handle());
  CASE_EXPECT_EQ(0, ep->retry_pending_messages(app.get_last_tick_time()));
  CASE_EXPECT_EQ(2, fixture.connector->attempts);
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  ep->add_connection_handle(*handle);
  handle->set_ready();
  CASE_EXPECT_EQ(1, ep->retry_pending_messages(app.get_last_tick_time()));
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({201}));
  CASE_EXPECT_EQ(2, fixture.connector->attempts);
}

CASE_TEST(atapp_connector, unversioned_discovery_refresh_reopens_failed_dial) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(fixture.discovery, 201, data));
  CASE_EXPECT_EQ(0, app.send_message(fixture.info.id(), 202, data));
  CASE_EXPECT_EQ(1, fixture.connector->attempts);
  fixture.info.set_listen(0, "ready://localhost:2");
  fixture.discovery->copy_from(fixture.info, atapp::etcd_discovery_node::node_version(), 0);
  app.trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, fixture.discovery);
  CASE_EXPECT_EQ(0, app.send_message(fixture.info.name(), 203, data));
  CASE_EXPECT_EQ(2, fixture.connector->attempts);
  auto *ep = app.get_endpoint(fixture.info.id());
  CASE_EXPECT_TRUE(ep != nullptr && ep->get_ready_connection_handle() != nullptr);
  if (ep == nullptr) return;
  CASE_EXPECT_EQ(3, ep->retry_pending_messages(app.get_last_tick_time()));
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({201, 202, 203}));
}

#if !defined(NDEBUG)
CASE_TEST(atapp_connector, nested_retry_preserves_binding_request_until_connect_returns) {
  struct refreshing_connector : pending_test_connector {
    using pending_test_connector::pending_test_connector;

    int32_t on_start_connect(const atapp::etcd_discovery_node &discovery, atapp::atapp_endpoint &endpoint,
                             const atbus::channel::channel_address_t &addr,
                             const atapp::atapp_connection_handle::ptr_t &handle) override {
      const auto result = pending_test_connector::on_start_connect(discovery, endpoint, addr, handle);
      if (attempts == 2) {
        auto update = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
        auto info = discovery.get_discovery_info();
        info.set_listen(0, "ready://localhost:2");
        update->copy_from(info, atapp::etcd_data_version(), 0);
        get_owner()->trigger_event_on_discovery_event(atapp::etcd_discovery_action_t::kPut, update);
        CASE_EXPECT_EQ(0, endpoint.retry_pending_messages(get_owner()->get_last_tick_time()));
        CASE_EXPECT_EQ(2, attempts);
      }
      return result;
    }
  };
  pending_test_apps fixture;
  const bool initialized = fixture.init<refreshing_connector>();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  auto restore = gsl::finally([] { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  auto &app = fixture.app;
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(fixture.discovery, 201, data));
  atapp::test_access::set_sys_now(atapp::app::get_sys_now() + app.get_configure_timer_interval());
  CASE_EXPECT_EQ(0, app.send_message(fixture.info.id(), 202, data));
  CASE_EXPECT_EQ(2, fixture.connector->attempts);
  atapp::test_access::set_sys_now((std::max)(app.get_next_tick_time(), atapp::app::get_sys_now()));
  app.tick();
  CASE_EXPECT_EQ(3, fixture.connector->attempts);
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({201, 202}));
}

CASE_TEST(atapp_connector, discovery_refresh_during_failed_dial_reopens_same_tick) {
  struct refreshing_connector : pending_test_connector {
    using pending_test_connector::pending_test_connector;

    int32_t on_start_connect(const atapp::etcd_discovery_node &discovery, atapp::atapp_endpoint &endpoint,
                             const atbus::channel::channel_address_t &addr,
                             const atapp::atapp_connection_handle::ptr_t &handle) override {
      const auto result = pending_test_connector::on_start_connect(discovery, endpoint, addr, handle);
      if (attempts == 1) {
        auto node = endpoint.get_discovery();
        auto info = node->get_discovery_info();
        info.set_listen(0, "ready://localhost:2");
        node->copy_from(info, atapp::etcd_data_version{}, 0);
        endpoint.test_update_discovery(node);
      }
      return result;
    }
  };

  pending_test_apps fixture;
  const bool initialized = fixture.init<refreshing_connector>();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto restore = gsl::finally([]() { atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now()); });
  atapp::test_access::set_sys_now(app.get_last_tick_time());
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(fixture.discovery, 201, data));
  CASE_EXPECT_EQ(1, fixture.connector->attempts);
  CASE_EXPECT_EQ(0, app.send_message(fixture.info.id(), 202, data));
  CASE_EXPECT_EQ(2, fixture.connector->attempts);
  atapp::test_access::set_sys_now(app.get_next_tick_time());
  app.tick();
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({201, 202}));
}

CASE_TEST(atapp_connector, shorter_timeout_checks_expiry_in_queue_order) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) {
    return;
  }
  auto &app = fixture.app;
  std::vector<int32_t> expired;
  auto restore = gsl::finally([&] {
    app.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  app.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &, const atapp::app::message_t &msg, int32_t err) {
        CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, err);
        expired.push_back(msg.type);
        return 0;
      });
  app.tick();
  // All five messages are enqueued outside tick at the same simulated time.
  const auto start = atapp::app::get_sys_now();
  const unsigned char payload[] = "order";
  auto enqueue = [&](int type, int seconds) {
    atapp::test_access::set_sys_now(start);
    atapp::test_access::set_message_timeout(app, seconds);
    CASE_EXPECT_EQ(0, app.send_message(fixture.discovery, type, {payload, sizeof(payload) - 1}));
  };
  // Simulate runtime configuration changes without changing any existing message's deadline.
  enqueue(101, 8);
  enqueue(102, 2);
  enqueue(103, 10);
  enqueue(104, 4);
  enqueue(105, 0);
  CASE_EXPECT_TRUE(app.get_configure_message_timeout() == std::chrono::seconds(8));
  auto *ep = app.get_endpoint(fixture.info.id());
  CASE_EXPECT_TRUE(ep != nullptr);
  if (ep == nullptr) {
    return;
  }
  // A shorter timeout applies to new messages. The head still owns the queue's timeout wakeup.
  const auto head = start + std::chrono::seconds(8);
  for (int seconds : {2, 4}) {
    CASE_EXPECT_EQ(head, ep->get_next_pending_message_timeout());
    atapp::test_access::set_sys_now(start + std::chrono::seconds(seconds));
    app.tick();
    CASE_EXPECT_EQ(5u, ep->get_pending_message_count());
    CASE_EXPECT_TRUE(expired.empty());
  }
  fixture.info.set_listen(0, "ready://localhost:2");
  fixture.discovery->copy_from(fixture.info, atapp::etcd_discovery_node::node_version(), 0);
  CASE_EXPECT_TRUE(app.mutable_endpoint(fixture.discovery) != nullptr);
  // Expired entries are removed once, even after the two live sends exhaust the batch.
  CASE_EXPECT_EQ(4, ep->retry_pending_messages(app.get_last_tick_time(), 2));
  CASE_EXPECT_TRUE(expired == std::vector<int32_t>({102, 104}));
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101, 103}));
  CASE_EXPECT_EQ(head, ep->get_next_pending_message_timeout());
  CASE_EXPECT_EQ(1, ep->retry_pending_messages(app.get_last_tick_time()));
  CASE_EXPECT_TRUE(fixture.connector->sent == std::vector<int32_t>({101, 103, 105}));
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(2u, expired.size());
}

CASE_TEST(atapp_connector, ready_queue_skips_expired_and_reschedules_remaining_messages) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  std::vector<int32_t> expired;
  auto restore = gsl::finally([&]() {
    app.set_evt_on_forward_response(nullptr);
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
  });
  app.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg, int32_t err) {
        CASE_EXPECT_EQ(fixture.info.id(), sender.id);
        CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, err);
        expired.push_back(msg.type);
        return 0;
      });
  app.tick();
  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(fixture.discovery, 201, data));
  auto *ep = app.get_endpoint(fixture.info.id());
  CASE_EXPECT_TRUE(ep != nullptr);
  if (ep == nullptr) return;
  const auto deadline = ep->get_next_pending_message_timeout();
  atapp::test_access::set_sys_now(deadline - std::chrono::seconds(1));
  app.tick();
  // Fill one send batch plus one more message. Only the next tick can drain the remainder.
  const int32_t limit = app.get_origin_configure().bus().loop_times();
  CASE_EXPECT_GT(limit, 0);
  if (limit <= 0) return;
  std::vector<int32_t> expected;
  for (int32_t i = 0; i < limit; ++i) {
    uint64_t sequence = static_cast<uint64_t>(i + 1);
    CASE_EXPECT_EQ(0, ep->push_forward_message(202 + i, sequence, data, nullptr));
    expected.push_back(202 + i);
  }
  fixture.info.set_listen(0, "ready://localhost:2");
  fixture.discovery->copy_from(fixture.info, atapp::etcd_discovery_node::node_version(), 0);
  CASE_EXPECT_EQ(0, app.send_message(fixture.discovery, 202 + limit, data));
  CASE_EXPECT_TRUE(ep->get_ready_connection_handle() != nullptr);
  atapp::test_access::set_sys_now(deadline);
  app.tick();
  CASE_EXPECT_TRUE(expired == std::vector<int32_t>({201}));
  // tick() may run several rounds. Check the recorded tick times instead of wall-clock speed.
  atapp::test_access::set_sys_now(app.get_next_tick_time());
  app.tick();
  expected.push_back(202 + limit);
  CASE_EXPECT_TRUE(fixture.connector->sent == expected);
  const auto &ticks = fixture.connector->send_ticks;
  CASE_EXPECT_EQ(expected.size(), ticks.size());
  if (ticks.size() == expected.size()) {
    CASE_EXPECT_TRUE(ticks.front() == ticks[limit - 1]);
    CASE_EXPECT_TRUE(ticks.back() >= ticks.front() + app.get_configure_timer_interval());
  }
  CASE_EXPECT_EQ(0u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(0u, ep->get_pending_message_size());
}
#endif

CASE_TEST(atapp_connector, handleless_pending_timeout_gc_and_cancel_preserve_sender) {
  pending_test_apps fixture;
  const bool initialized = fixture.init();
  CASE_EXPECT_TRUE(initialized);
  if (!initialized) return;
  auto &app = fixture.app;
  auto &info = fixture.info;
  auto &discovery = fixture.discovery;

  struct response_record {
    uint64_t sender_id = 0;
    std::string sender_name;
    const atapp::atapp_endpoint *remote = nullptr;
    int32_t type = 0;
    int32_t error_code = 0;
  };
  std::vector<response_record> responses;
  auto restore = gsl::finally([&]() {
    app.set_evt_on_forward_response(nullptr);
#if !defined(NDEBUG)
    atapp::test_access::set_sys_now(atfw::util::time::time_utility::sys_now());
#endif
  });
  app.set_evt_on_forward_response(
      [&](atapp::app &, const atapp::app::message_sender_t &sender, const atapp::app::message_t &msg, int32_t err) {
        responses.push_back({sender.id, std::string(sender.name), sender.remote, msg.type, err});
        return 0;
      });

  const unsigned char payload[] = "pending";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};

  // Explicit removal without any handle/connector must notify EN_ATBUS_ERR_CLOSING with sender info.
  CASE_EXPECT_EQ(0, app.send_message(discovery, 201, data));
  auto *ep = app.get_endpoint(info.id());
  CASE_EXPECT_TRUE(ep != nullptr && !ep->has_connection_handle());
  if (ep == nullptr) return;
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  app.remove_endpoint(info.id());
  CASE_EXPECT_EQ(1u, responses.size());
  if (responses.size() == 1u) {
    CASE_EXPECT_EQ(info.id(), responses[0].sender_id);
    CASE_EXPECT_EQ(info.name(), responses[0].sender_name);
    CASE_EXPECT_EQ(ep, responses[0].remote);
    CASE_EXPECT_EQ(201, responses[0].type);
    CASE_EXPECT_EQ(EN_ATBUS_ERR_CLOSING, responses[0].error_code);
  }

#if !defined(NDEBUG)
  responses.clear();
  // The old endpoint's weak waker must not block its replacement.
  CASE_EXPECT_EQ(0, app.send_message(discovery, 202, data));
  ep = app.get_endpoint(info.id());
  CASE_EXPECT_TRUE(ep != nullptr && !ep->has_connection_handle());
  if (ep == nullptr) return;
  const auto gc_time = ep->get_gc_timepoint();

  // First message expires without handle -> sender info must still be populated.
  atapp::test_access::set_sys_now(ep->get_next_pending_message_timeout());
  app.tick();
  CASE_EXPECT_EQ(1u, responses.size());
  if (responses.size() == 1u) {
    CASE_EXPECT_EQ(info.id(), responses[0].sender_id);
    CASE_EXPECT_EQ(info.name(), responses[0].sender_name);
    CASE_EXPECT_EQ(ep, responses[0].remote);
    CASE_EXPECT_EQ(202, responses[0].type);
    CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, responses[0].error_code);
  }

  // Enqueue a second message right before GC timepoint -> GC must wait for pending expiry.
  const auto before_gc = gc_time - std::chrono::seconds(2);
  atapp::test_access::set_sys_now(before_gc);
  app.tick();
  CASE_EXPECT_EQ(ep, app.get_endpoint(info.id()));
  if (ep != app.get_endpoint(info.id())) return;
  CASE_EXPECT_EQ(0, app.send_message(info.id(), 203, data));
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  const auto deadline = ep->get_next_pending_message_timeout();
  CASE_EXPECT_TRUE(deadline > gc_time);

  atapp::test_access::set_sys_now(gc_time);
  app.tick();
  CASE_EXPECT_EQ(ep, app.get_endpoint(info.id()));
  if (ep != app.get_endpoint(info.id())) return;
  CASE_EXPECT_EQ(1u, ep->get_pending_message_count());
  CASE_EXPECT_EQ(1u, responses.size());

  // Once the pending message times out, GC immediately reclaims the idle endpoint.
  atapp::test_access::set_sys_now(deadline);
  app.tick();
  CASE_EXPECT_EQ(2u, responses.size());
  if (responses.size() == 2u) {
    CASE_EXPECT_EQ(info.id(), responses[1].sender_id);
    CASE_EXPECT_EQ(info.name(), responses[1].sender_name);
    CASE_EXPECT_EQ(203, responses[1].type);
    CASE_EXPECT_EQ(EN_ATBUS_ERR_NODE_TIMEOUT, responses[1].error_code);
  }
  CASE_EXPECT_TRUE(app.get_endpoint(info.id()) == nullptr);
#endif
}

CASE_TEST(atapp_connector, get_address_type) {
  atframework::atapp::app app;

  CASE_EXPECT_EQ(app.get_address_type("unknown://localhost"),
                 static_cast<uint32_t>(atframework::atapp::app::address_type_t::kNone));

  CASE_EXPECT_TRUE(!!(app.get_address_type("mem://0x12345678") &
                      static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalHost)));
  CASE_EXPECT_TRUE(!!(app.get_address_type("mem://0x12345678") &
                      static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalProcess)));

  CASE_EXPECT_TRUE(!!(app.get_address_type("shm://0x12345678") &
                      static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalHost)));
  CASE_EXPECT_TRUE(!(app.get_address_type("shm://0x12345678") &
                     static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalProcess)));

  CASE_EXPECT_TRUE(!!(app.get_address_type("unix:///tmp/path.sock") &
                      static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalHost)));
  CASE_EXPECT_TRUE(!(app.get_address_type("unix:///tmp/path.sock") &
                     static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalProcess)));

  CASE_EXPECT_TRUE((app.get_address_type("ipv4://127.0.0.1:1234") &
                    static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalHost)));
  CASE_EXPECT_TRUE(!(app.get_address_type("ipv4://127.0.0.1:1234") &
                     static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalProcess)));
  CASE_EXPECT_TRUE(!(app.get_address_type("ipv4://1.2.3.4:1234") &
                     static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalHost)));

  CASE_EXPECT_TRUE((app.get_address_type("atcp://::1:1234") &
                    static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalHost)));
  CASE_EXPECT_TRUE(!(app.get_address_type("atcp://::1:1234") &
                     static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalProcess)));
  CASE_EXPECT_TRUE(!(app.get_address_type("atcp://2000::1:1234") &
                     static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalHost)));

  CASE_EXPECT_TRUE(!(app.get_address_type("dns://localhost:1234") &
                     static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalHost)));
  CASE_EXPECT_TRUE(!(app.get_address_type("dns://localhost:1234") &
                     static_cast<uint32_t>(atframework::atapp::app::address_type_t::kLocalProcess)));
}
