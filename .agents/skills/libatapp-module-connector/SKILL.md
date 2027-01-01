---
name: libatapp-module-connector
description: "Use when: writing libatapp modules, connectors, endpoint management, connection handles, message routing, suspend_stop logic, or multi-node tests."
---

# Module System & Connector Architecture (libatapp)

## Module System

### Module Lifecycle

Modules inherit `atframework::atapp::module_impl` and are registered with `app.add_module(ptr)`.

**Lifecycle call order:**

```
on_bind()        ← Module added to app (get_app() available after)
  │
setup(conf)      ← Config loaded, before init (can modify conf)
  │
init()           ← Pure virtual; must implement (return 0 = success)
  │
ready()          ← All modules initialized; app fully ready
  │
┌─── tick loop ───────────────────────────────────────────┐
│ tick()         ← Called every timer.tick_interval        │
│                  Return > 0 = busy (prevents sleep)     │
│ prereload()    ← Before config reload (if triggered)    │
│ reload()       ← After config reloaded                  │
│ setup_log()    ← Log config changed                     │
└─────────────────────────────────────────────────────────┘
  │
stop()           ← App stopping; return non-zero = async stop
  │
timeout()        ← Called if stop exceeds deadline
  │
cleanup()        ← Final resource release
  │
on_unbind()      ← Module removed from app
```

### Writing a Module

```cpp
#include <atframe/atapp_module_impl.h>

class my_module : public atframework::atapp::module_impl {
public:
    int init() override {
        // Access app config: get_app()->get_origin_configure()
        // Access bus node: get_app()->get_bus_node()
        return 0;  // 0 = success
    }

    int reload() override {
        // Re-read configuration values
        return 0;
    }

    int stop() override {
        if (!all_done()) {
            // Async stop: will be called again
            suspend_stop(std::chrono::seconds(30), [this]() {
                return all_done();
            });
            return 1;  // non-zero = still stopping
        }
        return 0;  // 0 = stop complete
    }

    int timeout() override {
        // Force-stop: deadline exceeded
        force_close_everything();
        return 0;
    }

    const char* name() const override { return "my_module"; }

    int tick() override {
        // Periodic work
        int busy = process_pending();
        return busy;  // > 0 = busy
    }
};
```

### suspend_stop

Delays module shutdown until a condition is met or timeout expires:

```cpp
suspend_stop(std::chrono::seconds(30), []() -> bool {
    return condition_met;  // return true = done, resume stop
});
```

- The check function is called each tick during stop phase
- If timeout expires without returning true, `timeout()` is called
- Multiple modules can suspend_stop concurrently; app waits for all

### Module Access Patterns

```cpp
// Inside a module:
get_app()                             // → app& (available after on_bind)
get_app()->get_id()                   // → app_id_t (bus ID)
get_app()->get_app_name()             // → const std::string&
get_app()->get_origin_configure()     // → const atapp::protocol::atapp_configure&
get_app()->get_bus_node()             // → atbus::node*
get_app()->is_running()               // → bool
get_app()->is_closing()               // → bool
get_app()->get_last_tick_time()       // → time_point
```

## Connector Architecture

### Connector Hierarchy

```
atapp_connector_impl (base)
  ├── atapp_connector_atbus    (libatbus message bus)
  └── atapp_connector_loopback (self-message delivery)
```

### Connector Interface

```cpp
class atapp_connector_impl {
public:
    // Address classification (pure virtual)
    virtual uint32_t get_address_type(const channel_address_t &addr) const noexcept = 0;

    // Lifecycle hooks
    virtual int32_t on_start_listen(const channel_address_t &addr);
    virtual int32_t on_start_connect(
        const etcd_discovery_node &discovery,
        atapp_endpoint &endpoint,
        const channel_address_t &addr,
        const atapp_connection_handle::ptr_t &handle);
    virtual int32_t on_close_connection(atapp_connection_handle &handle);

    // Message I/O
    virtual int32_t on_send_forward_request(
        atapp_connection_handle *handle,
        int32_t type,
        uint64_t *msg_sequence,
        gsl::span<const unsigned char> data,
        const atapp::protocol::atapp_metadata *metadata);
    virtual void on_receive_forward_response(...);

    // The endpoint applies the full update. Only invalidate routes when routing inputs may have changed.
    virtual void on_discovery_event(etcd_discovery_action_t, const etcd_discovery_node::ptr_t &,
                                    bool route_changed = true);
};
```

### Address Types (bitfield)

```cpp
address_type_t:
  kNone         = 0x0000   // Unknown / not handled
  kDuplex       = 0x0001   // Full duplex (e.g., TCP)
  kSimplex      = 0x0002   // One-way only
  kLocalHost    = 0x0004   // Same machine (e.g., shm://, unix://)
  kLocalProcess = 0x0008   // Same process (e.g., mem://)
```

Address scheme to type mapping (atbus connector):

| Scheme                         | Address Type             |
| ------------------------------ | ------------------------ |
| `mem://`                       | kDuplex \| kLocalProcess |
| `shm://`                       | kDuplex \| kLocalHost    |
| `unix://`                      | kDuplex \| kLocalHost    |
| `ipv4://`, `ipv6://`, `dns://` | kDuplex                  |
| `atcp://`                      | kDuplex                  |

### Writing a Custom Connector

```cpp
class my_connector : public atframework::atapp::atapp_connector_impl {
public:
    uint32_t get_address_type(const channel_address_t &addr) const noexcept override {
        if (addr.scheme == "myproto") {
            return address_type_t::kDuplex;
        }
        return address_type_t::kNone;  // Don't handle this scheme
    }

    int32_t on_start_connect(
        const etcd_discovery_node &discovery,
        atapp_endpoint &endpoint,
        const channel_address_t &addr,
        const atapp_connection_handle::ptr_t &handle) override {
        // Establish connection to remote node
        // When ready: handle->set_ready()
        return 0;
    }

    int32_t on_send_forward_request(
        atapp_connection_handle *handle,
        int32_t type,
        uint64_t *msg_sequence,
        gsl::span<const unsigned char> data,
        const atapp::protocol::atapp_metadata *metadata) override {
        // Send data via custom transport
        return 0;
    }
};
```

## ATBus Connector Routing

Trace `resolve_route()`, `refresh_route()` and `ensure_connection()` in that order.
See the [routing design](../../../docs/atbus-routing.md) for examples and tests.

- The application dispatches each protocol to its owning connector. Keep
  protocol selection in that layer. The atbus connector can rely on this
  contract when evaluating the supplied addresses.
- Route by node ID. Node names must be unique. Different IDs sharing a name
  have undefined behavior. If a collision occurs, service discovery is
  expected to publish a rename for the old ID. Keep name reconciliation
  out of the atbus connector.
- Use one physical next hop per target. Respect the bus-managed upstream
  and passive downstream policies.
- Check a direct candidate before its ancestors. A missing discovery record
  blocks further lookup unless the candidate already has a permitted physical
  connection. A business handle's Ready state cannot substitute for it.
- Mark affected targets dirty on changes. Wake queued endpoints and revalidate
  when sending or retrying.
- Preserve the explicit first connection attempt. Only live queued messages
  drive later attempts. The physical ID owns the shared deadline and in-flight
  attempt. Never scan dependents to infer demand.
- Check `bus.reconnect_start_interval` (2s) and `bus.reconnect_max_interval`
  (60s). Verify that idle disconnects do not redial and that a passive
  connection can still wake pending endpoints.
- Removing a business handle must preserve a shared physical record needed by
  other endpoints or its cooldown.

## Connection Handle

`atapp_connection_handle` wraps an individual connection:

```cpp
struct flags_t {
    kReady   = 0,   // Connection is ready for I/O
    kClosing = 1,   // Connection is shutting down
};

// Key methods:
handle->check_flag(flags_t::kReady)    // Is connection ready?
handle->set_flag(flags_t::kReady, true)
handle->get_private_data<MyType>()     // Typed private data
handle->set_private_data(ptr, destructor_fn)
handle->on_destroy = callback          // Cleanup callback
```

## Endpoint Lifecycle

`atapp_endpoint` represents a remote node with message queuing:

```
Discovery event (node discovered)
  │
  ▼
Create endpoint → bind discovery_node
  │
  ▼
Connector attempts connection → creates connection_handle
  │
  ▼
Connection ready (handle.kReady = true)
  ├── Retry pending messages → send via connector
  └── New messages sent directly
  │
  ▼
Connection lost
  ├── New messages queued as pending
  └── Connector reconnects (if applicable)
  │
  ▼
GC timeout → endpoint removed (if no activity)
```

### Pending Message Queue

When no ready connection exists, messages are queued:

```cpp
struct pending_message_t {
    raw_time_t expired_timepoint;  // When message expires
    int32_t type;                  // Message type
    uint64_t message_sequence;     // Unique sequence ID
    std::vector<unsigned char> data;
    std::unique_ptr<atapp::protocol::atapp_metadata> metadata;
};
```

- `push_forward_message()` — queue a message
- `retry_pending_messages()` — send queued messages when connection becomes ready
- `get_pending_message_count()` / `get_pending_message_size()` — inspect queue
- Messages expire based on `expired_timepoint`; expired messages are discarded

## Testing Modules and Connectors

Read `../testing/references/test-design-and-acceptance.md` before designing or reviewing cases. Use the exact nearest
test source for fixtures/helpers; do not copy the former schematic structs or invent a generic event-loop helper.

- Exercise module lifecycle, connector routing, pending messages, retries, and cleanup through real in-process app,
  connector, endpoint, and discovery objects. Use multi-app/atbus setup only when cross-node behavior is the subject.
- For asynchronous I/O, pump the existing fixture until a named observable condition, then assert that condition and the
  business result. A short yield and wall timeout may help libuv progress/prevent a hang, but neither is the oracle.
- Use `atapp::test_access::set_sys_now(...)` only in Debug builds to test timers. It changes process-global time.
  Keep affected cases serial, avoid cross-app interference, and restore the project clock on every exit.
- Do not enlarge idle timeouts, retry budgets, expiry, discovery labels, or readiness data merely to keep a connection
  alive until green. Change such configuration only when source-backed isolation is required and the value is outside the
  behavior being asserted; document that boundary in the case.
- Build discovery/config inputs from current generated protobuf types and a nearby contract-valid fixture. Vary one
  behavior-relevant field and assert messages, endpoint/handle state, callbacks, errors, pending queues, and cleanup.
- `CASE_EXPECT_*` is non-fatal. Guard dependent operations after setup failure, and clean shared libuv/module/discovery
  state so case order cannot change results.

## Common Pitfalls

1. **Module init order**: `init()` is called in registration order. If module B depends on module A, register A first.

2. **Pending message overflow**: If connection never becomes ready and messages have long expiry, memory grows. Monitor `get_pending_message_size()`.

3. **Connector address overlap**: If two connectors handle the same scheme, the first registered one wins. Check `get_address_type()` returns `kNone` for schemes you don't handle.

4. **stop() return value**: Return 0 = stop complete. Return non-zero = will be called again. Forgetting to eventually return 0 causes the app to hang until timeout.

5. **Timer lazy init**: `add_custom_timer()` before the first `tick()` may fail because the jiffies timer controller isn't initialized yet. Call is safe after first `tick()` or after `process_custom_timers()` runs.
