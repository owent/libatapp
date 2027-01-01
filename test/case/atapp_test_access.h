// Copyright 2026 atframework

#pragma once

#include <atframe/atapp.h>
#include <atframe/connectors/atapp_connector_atbus.h>
#include <atframe/modules/service_discovery_module.h>
#include <google/protobuf/util/json_util.h>

#include <memory>
#include <string>

#include "frame/test_macros.h"

LIBATAPP_MACRO_NAMESPACE_BEGIN

class test_access {
  using connector_ptr = std::shared_ptr<atapp_connector_atbus>;

 public:
  // One simulated etcd context keeps ownership stable across PUT, DELETE and snapshot events.
  static etcd_watcher::watch_event_fn_t_ptr topology_watch(app &owner) {
    static const auto context = std::make_shared<service_discovery_module::service_discovery_cluster_context>();
    return owner.get_service_discovery_module()->create_topology_watcher_callback_list_wrapper(context);
  }

  static void publish_topology(app &owner, app_id_t id, const protocol::atapp_topology_info *info) {
    const auto &peers = owner.get_service_discovery_module()->get_topology_info_set();
    auto previous = peers.find(id);
    etcd_response_header header{};
    header.revision = previous == peers.end() ? 1 : previous->second.version.modify_revision + 1;
    etcd_watcher::response_t body{};
    body.events.emplace_back();
    auto &event = body.events.back();
    event.evt_type = info != nullptr ? etcd_watch_event::kPut : etcd_watch_event::kDelete;
    event.kv.key = "/topology/" + std::to_string(id);
    event.kv.mod_revision = header.revision;
    if (info != nullptr) {
      event.kv.create_revision = 1;
      event.kv.version = header.revision;
      const auto status = ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::util::MessageToJsonString(*info, &event.kv.value);
      CASE_EXPECT_TRUE(status.ok());
    }
    (*topology_watch(owner))(header, body);
  }

  static void put_topology_peer(app &owner, const protocol::atapp_topology_info &info) {
    publish_topology(owner, info.id(), &info);
  }

  static void put_topology_peer(app &owner, app_id_t id, app_id_t parent) {
    protocol::atapp_topology_info peer;
    peer.set_id(id);
    peer.set_upstream_id(parent);
    put_topology_peer(owner, peer);
  }

  static void delete_topology_peer(app &owner, app_id_t id) { publish_topology(owner, id, nullptr); }

  static void put_parent_child(app &parent, app &child) {
    put_topology_peer(parent, child.get_app_id(), parent.get_app_id());
    put_topology_peer(child, parent.get_app_id(), 0);
  }

  static void put_siblings(app &parent, app &first, app &second) {
    put_parent_child(parent, first);
    put_parent_child(parent, second);
    put_topology_peer(first, second.get_app_id(), parent.get_app_id());
    put_topology_peer(second, first.get_app_id(), parent.get_app_id());
  }

#if !defined(NDEBUG)
  using connection_handle_debug_info = atapp_connector_atbus::test_connection_handle_debug_info;

  static void set_sys_now(atfw::util::time::time_utility::raw_time_t tp) noexcept { app::test_set_sys_now(tp); }

  static void set_retry_intervals(app &owner, int64_t start, int64_t limit) {
    auto *bus = owner.conf_.origin.mutable_bus();
    bus->mutable_reconnect_start_interval()->set_seconds(start);
    bus->mutable_reconnect_max_interval()->set_seconds(limit);
  }

  static protocol::atbus_topology &mutable_topology(app &owner) {
    return *owner.conf_.origin.mutable_bus()->mutable_topology();
  }

  static void set_allow_direct(app &owner, bool enabled) {
    mutable_topology(owner).mutable_rule()->set_allow_direct_connection(enabled);
    owner.get_atbus_connector()->reload();
  }

  static void set_message_timeout(app &owner, int64_t seconds) {
    owner.conf_.origin.mutable_timer()->mutable_message_timeout()->set_seconds(seconds);
  }

  static void set_atbus_connector(app &owner, const connector_ptr &connector) { owner.atbus_connector_ = connector; }

  static atbus::bus_id_t proxy_bus_id(const connector_ptr &connector, atbus::bus_id_t id) noexcept {
    return connector->test_get_connection_handle_proxy_bus_id(id);
  }

  static bool has_handle(const connector_ptr &connector, atbus::bus_id_t id) noexcept {
    return connector->test_has_connection_handle(id);
  }

  static bool is_ready(const connector_ptr &connector, atbus::bus_id_t id) noexcept {
    return connector->test_is_connection_handle_ready(id);
  }

  static bool has_lost_topology(const connector_ptr &connector, atbus::bus_id_t id) noexcept {
    return connector->test_has_lost_topology_flag(id);
  }

  static uint32_t retry_times(const connector_ptr &connector, atbus::bus_id_t id) noexcept {
    return connector->test_get_connection_handle_reconnect_retry_times(id);
  }

  static void set_ready(const connector_ptr &connector, atbus::bus_id_t id) {
    connector->test_set_handle_ready_by_bus_id(id);
  }

  static void set_unready(const connector_ptr &connector, atbus::bus_id_t id) {
    connector->test_set_handle_unready_by_bus_id(id);
  }

  static size_t route_visits(const connector_ptr &connector) { return connector->test_route_visits_; }
  static size_t proxy_visits(const connector_ptr &connector) { return connector->test_proxy_visits_; }
  static size_t resolutions(const connector_ptr &connector) { return connector->test_route_resolutions_; }

  static connection_handle_debug_info handle_info(const connector_ptr &connector, atbus::bus_id_t id) noexcept {
    return connector->test_get_connection_handle_debug_info(id);
  }
#endif
};

LIBATAPP_MACRO_NAMESPACE_END
