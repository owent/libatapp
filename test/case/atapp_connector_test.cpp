// Copyright 2026 atframework

#include <atframe/atapp.h>

#include <common/file_system.h>

#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <vector>

#include "frame/test_macros.h"

CASE_TEST(atapp_connector, retry_without_handle_does_not_redial_during_bind) {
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
        const unsigned char payload[] = "nested";
        CASE_EXPECT_EQ(0, get_owner()->send_message(endpoint.get_id(), 101,
                                                    gsl::span<const unsigned char>{payload, sizeof(payload) - 1}));
      }
      pending = handle;
      return 0;
    }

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
  atapp::protocol::atapp_discovery info;
  info.set_id(2);
  info.add_listen("retry://localhost:1");
  auto discovery = atfw::util::memory::make_strong_rc<atapp::etcd_discovery_node>();
  discovery->copy_from(info, atapp::etcd_discovery_node::node_version(), 0);
  const unsigned char payload[] = "retry";
  const gsl::span<const unsigned char> data{payload, sizeof(payload) - 1};
  CASE_EXPECT_EQ(0, app.send_message(discovery, 99, data));
  CASE_EXPECT_EQ(1, connector->attempts);
  CASE_EXPECT_EQ(0, app.send_message(info.id(), 100, data));
  CASE_EXPECT_EQ(2, connector->attempts);
  CASE_EXPECT_EQ(0, app.send_message(discovery, 102, data));
  CASE_EXPECT_EQ(2, connector->attempts);
  auto *endpoint = app.get_endpoint(info.id());
  CASE_EXPECT_TRUE(endpoint && endpoint->has_connection_handle());
  if (endpoint) CASE_EXPECT_EQ(4u, endpoint->get_pending_message_count());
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
