// Copyright 2026 atframework

#pragma once

#if !defined(NDEBUG)
#  include <atframe/atapp.h>
#  include <atframe/connectors/atapp_connector_atbus.h>

LIBATAPP_MACRO_NAMESPACE_BEGIN

class test_access {
  using connector_ptr = std::shared_ptr<atapp_connector_atbus>;

 public:
  using connection_handle_debug_info = atapp_connector_atbus::test_connection_handle_debug_info;

  static void set_sys_now(atfw::util::time::time_utility::raw_time_t tp) noexcept { app::test_set_sys_now(tp); }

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

  static connection_handle_debug_info handle_info(const connector_ptr &connector, atbus::bus_id_t id) noexcept {
    return connector->test_get_connection_handle_debug_info(id);
  }
};

LIBATAPP_MACRO_NAMESPACE_END
#endif
