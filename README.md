# libatapp

用于搭建高性能、全异步(a)的跨平台应用框架库。

[![ci-badge]][ci-link]
[![codeql-badge]][codeql-link]
[![codecov-badge]][codecov-link]
![license-badge]

[ci-badge]: https://github.com/atframework/libatapp/actions/workflows/main.yml/badge.svg "Github action build status"
[ci-link]:  https://github.com/atframework/libatapp/actions/workflows/main.yml "Github action build status"
[codeql-badge]: https://github.com/atframework/libatapp/actions/workflows/codeql.yml/badge.svg "CodeQL"
[codeql-link]:  https://github.com/atframework/libatapp/actions/workflows/codeql.yml "CodeQL"
[codecov-badge]: https://codecov.io/gh/owent/libatapp/branch/main/graph/badge.svg
[codecov-link]: https://codecov.io/gh/owent/libatapp
[license-badge]: https://img.shields.io/github/license/atframework/libatapp

## AUDP 命令连接

支持 AUDP v1 的 libatbus 可以通过 `audp://127.0.0.1:21437` 监听。命令客户端在只有 AUDP 可选时使用该地址，
以临时节点 ID 0 发起可靠有序连接。服务端和命令客户端共用应用配置。以下例子使用服务端 ID 1，凭据取
`atapp.bus.access_tokens` 中的第一项；部署时应填入至少 32 字节的随机凭据，并设置相应的 `access_token_max_number`。

```yaml
atapp:
  id: 1
  bus:
    listen: ["audp://127.0.0.1:21437"]
    access_token_max_number: 1
    # access_tokens 由部署配置提供
    audp:
      permissions:
        - { credential_index: 0, bus_id: 0, incoming: true, commands: true }
        - { credential_index: 0, bus_id: 1, outgoing: true }
```

第一条规则允许持有该凭据的临时客户端执行命令，第二条允许客户端验证目标服务。普通节点按实际 bus ID 配置入站和出站权限。
命令等待已验签并与本次请求匹配的响应，连接提前关闭或超时会返回错误。小包默认合并，将
`audp.disable_send_coalesce` 设为 `true` 可关闭合并。`audp.redundancy_ratio` 默认为 `0`，发送端不发送主动副本和 XOR 修复包。
`max_udp` 以 UDP 负载字节计，默认在 IPv4 使用 1472、IPv6 使用 1452。`disabled_modes` 的第 N 位禁止交付模式 N，
默认为 `0`，允许全部四种模式。拨号端默认请求可靠、有序模式。`combined_registration` 可显式开启合并注册应答。

## CI Job Matrix

| Target System | Toolchain          | Note                  |
| ------------- | ------------------ | --------------------- |
| Linux         | GCC                |                       |
| Linux         | Clang              | With libc++           |
| Windows       | Visual Studio 2026 | Dynamic linking       |
| Windows       | Visual Studio 2026 | Static linking        |
| macOS         | AppleClang         | With libc++           |

## 依赖

+ 支持C++17的编译器(为了代码尽量简洁,特别是少做无意义的平台兼容，所以不支持过低版本的编译器)
  > + GCC: 7.1 及以上
  > + Clang: 7 及以上
  > + VC: VS2022 及以上

+ [cmake](https://cmake.org/download/) 3.24.0 以上

## Clangd 配置参考

本仓库默认使用 `build_jobs_cmake_tools` 作为编译数据库目录（由 CMake 生成 `compile_commands.json`）。建议保持与当前设置一致：

**.clangd（可选）**

```yaml
CompileFlags:
    CompilationDatabase: build_jobs_cmake_tools

Index:
    Background: Build

Diagnostics:
    UnusedIncludes: Strict
```

**VS Code settings**

```json
{
    "C_Cpp.intelliSenseEngine": "disabled",
    "clangd.enable": true,
    "clangd.arguments": [
        "--compile-commands-dir=${workspaceFolder}/build_jobs_cmake_tools",
        "--background-index",
        "--clang-tidy",
        "--completion-style=detailed",
        "--header-insertion=iwyu",
        "-j=8"
    ]
}
```

**MSVC + clangd --query-driver 推荐配置**

当使用 MSVC 工具链时，建议显式配置 `--query-driver` 以便 clangd 正确读取 MSVC 的系统头与内置宏：

```jsonc
{
    "clangd.arguments": [
        // 使用环境变量（推荐，VS 开发者命令行会注入 VCToolsInstallDir）
        "--query-driver=${env:VCToolsInstallDir}bin/Hostx64/x64/cl.exe",

        // 通配符版本（多个版本时会选择第一个匹配项）
        "--query-driver=C:/Program Files/Microsoft Visual Studio/*/Community/VC/Tools/MSVC/*/bin/Hostx64/x64/cl.exe"
    ]
}
```

**显式指定 C++ 标准（CMake 配置）**

如果需要固定 `__cplusplus` 版本，可通过 CMake 统一指定标准（示例：C++20）：

```jsonc
{
    "cmake.configureSettings": {
        "CMAKE_CXX_STANDARD": "20",
        "CMAKE_CXX_STANDARD_REQUIRED": "ON"
    }
}
```

说明：只有在 MSVC 下 clangd 不识别 `-std:c++latest` 和 `/std:c++latest` 时，才需要使用以上方式固定标准。使用 `CMAKE_CXX_STANDARD` 通常兼容性更好；`--query-driver` 不影响单独打开的 `.h` 文件，仅影响带编译命令的翻译单元。两者可二选一使用。

## 增量构建稳定性

不得无条件 `touch` 或同内容覆盖 `add_custom_command`、`add_custom_target`、`add_executable`、`add_library`、
`target_sources` 所依赖的代码和资源，包括生成、复制及其他非手写文件。生成规则应准确声明
`OUTPUT`/`BYPRODUCTS` 与 `DEPENDS`/`DEPFILE`，并使用内容稳定的生成方式，或写临时文件后通过
`cmake -E copy_if_different` 发布。确需 witness 时使用不参与编译、链接、打包或安装的独立 stamp 文件。

## GET START

### 最小化服务器

```cpp
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include <uv.h>

#include <atframe/atapp.h>
#include <common/file_system.h>

static int app_handle_on_msg(atframework::atapp::app &app, const atframework::atapp::app::message_sender_t& source, const atframework::atapp::app::message_t &msg) {
    std::string data;
    data.assign(reinterpret_cast<const char *>(msg.data), msg.data_size);
    FWLOGINFO("receive a message(from {:#x}, type={}) {}", source.id, msg.type, data);

    return app.get_bus_node()->send_data(source.id, msg.type, msg.data, msg.data_size);
}

static int app_handle_on_response(atframework::atapp::app & app, const atframework::atapp::app::message_sender_t& source, const atframework::atapp::app::message_t & msg, int32_t error_code) {
    if (error_code < 0) {
        FWLOGERROR("send data from {:#x} to {:#x} failed, sequence: {}, code: {}", app.get_id(), source.id, msg.msg_sequence, error_code);
    } else {
        FWLOGDEBUG("send data from {:#x} to {:#x} got response, sequence: {}", app.get_id(), source.id, msg.msg_sequence);
    }
    return 0;
}

int main(int argc, char *argv[]) {
    atframework::atapp::app app;

    // 设置工程目录，不设置的话日志打印出来都是绝对路劲，比较长
    {
        std::string proj_dir;
        atfw::util::file_system::dirname(__FILE__, 0, proj_dir, 2); // 设置当前源文件的2级父目录为工程目录
        atfw::util::log::log_formatter::set_project_directory(proj_dir.c_str(), proj_dir.size());
    }

    // setup handle
    app.set_evt_on_forward_request(app_handle_on_msg);         // 注册接收到数据后的回调
    app.set_evt_on_forward_response(app_handle_on_response);   // 注册发送消息失败的回调

    // run with default loop in libuv
    return app.run(uv_default_loop(), argc, (const char **)argv, nullptr);
}
```

### 待发消息与重连

选路顺序、退避时序、配置迁移和边界条件见
[atbus 单层代理选路与按需重连设计](docs/atbus-routing.md)。

同一端点建连失败且没有取得连接句柄时，`libatapp` 在一个 `timer.tick_interval` 内复用待发队列，
避免每次发送都重新尝试建连。对无版本的服务发现节点，`mutable_endpoint()` 重复查找同一实例时复用已应用的配置。
业务节点的服务发现变更统一由 etcd watch 下发。应用收到 PUT 后更新索引和端点，按需标记路由失效。
本端修改 scope、命名空间或标签后，先将新元数据提交到 etcd，等本地 watch 收到影响选路的变更后再重算路由。
业务代码不要原地改写缓存中的 discovery。watch 复用同一实例时，由 PUT 显式通知端点。
更换无版本实例或重载继承标签配置后，下一次查找会重新应用配置。
只有原 ID 为 0 且名称为空时，才允许原地设置 discovery 的 ID 和名称。更名或更换 ID 时应使用新的 discovery 对象。
同名服务换用新的非零 ID 时，原有待发消息仍按旧 ID 投递或超时。旧端点重连后，按名称发送的消息仍发往新实例。
如果旧 ID 没有收到 DELETE，仍有连接的旧端点会等待一个 `timer.endpoint_gc_timeout`。
收到该 ID 的新 PUT 后只清除替换标记，保留原有唤醒。唤醒到期时按端点当前状态判断是否回收。
等待期间发送消息、收到远端请求或响应会延后回收。本地发送失败、超时和关闭产生的响应不会延后回收。
待发队列和依赖该代理的下游清空后才会释放。
这项检查只清理本地端点和连接，不改写服务发现或拓扑数据。
服务发现模块更新注册表后，应用按下发的 ID 和名称选择端点，更新索引和端点数据后通知连接器。
连接器通过 `on_discovery_event(action, node, route_changed)` 接收通知。仅无关元数据变化时，
`route_changed` 为 `false`，端点仍应用完整的服务发现数据，atbus 跳过路由失效处理。显式通知默认传入 `true`。
自定义连接器覆写此虚函数时需增加第三个 `bool` 参数并重新编译。回调中不应再次触发服务发现事件。
重入时，应用仍更新端点数据和索引，但会跳过所有连接器的嵌套通知，包括其他端点的 PUT 和 DELETE。
嵌套更新仍会使受影响的 atbus 路由失效。本轮回调结束后，新事件仍会正常通知。
相同 ID 更名后，旧名称不再指向该端点。
使用更名前的快照发送时，端点按该 ID 当前注册的名称和地址建连。
同一服务发现上下文中，较旧的 etcd 修订不会覆盖新注册的地址。旧键的 DELETE 和快照清理只删除匹配的实例。

atbus 业务端点需要目标的服务发现数据和成功应用的拓扑 PUT。先收到服务发现时，消息按原期限排队。
按 ID 首次向远端发送时，若目标尚无服务发现数据，即使已收到拓扑或启用 atbus 回退也返回 `EN_ATBUS_ERR_ATNODE_NOT_FOUND`。
此时不创建端点、不缓存消息。调用方应在服务发现数据到达后重新发送。
只有其他节点引用该 ID 形成的拓扑占位，或拓扑 PUT 因成环尚未生效时，均不拨号或发送。
拓扑 DELETE 后重新等待该 ID 的有效 PUT。等待期间保留对端主动接入的物理连接，条件满足后可以复用。

每个目标独立选择一个物理下一跳。拓扑迁移成功后，目标自身的可用直连可继续使用，包括对端主动接入的连接。
直连断开后按最新拓扑选路。直属上游由 libatbus 恢复，下游等待对方接入。
允许直连时，先检查目标自身，再沿拓扑逐级检查上游。可以复用当前候选自身符合策略的物理直连。
候选缺少服务发现记录时就地等待。记录存在却只有单工地址或没有可用入口时，才继续检查上一级。
若整条路径都没有可用入口，后续消息直接排队，等待相关数据变化或被动接入。
候选已在总线注册但数据通道尚未就绪时，追加消息沿用等待结果。通道就绪或端点移除后再检查队列。
跨级下游的拓扑断开时，旧首跳接入不能恢复转发，须等拓扑恢复后重新选路。
例如 4 → 2 → 5 中，4 只有单工地址，2 缺少记录且没有物理直连，即使 5 已经就绪，4 也会等待 2。
2 的业务端点通过 5 发送成功，并不表示其他目标可以借用这条业务路由。

拓扑和服务发现更新会标记受影响的路由。有待发消息的端点可以在下一帧重新选路，空闲目标等到发送时再处理。
显式创建业务端点保留首次建连机会。发送返回 `EN_ATBUS_ERR_ATNODE_NO_CONNECTION` 或
`EN_ATBUS_ERR_ATNODE_INVALID_ID` 时，句柄转为未就绪。消息成功入队后由端点驱动后续重试。

同一物理节点的所有使用者共用拨号状态和退避期限。默认 `bus.reconnect_start_interval` 为 2 秒，
`bus.reconnect_max_interval` 为 60 秒。连续失败时依次等待 2、4、8、16、32、60 秒，此后每次等待 60 秒。
只要仍有有效待发消息，重试就不受次数限制。新增消息、换绑和重复通知都不会缩短已确定的退避。
队列排空、消息全部超时或空闲连接断开后，libatapp 停止主动重试。被动接入仍可唤醒等待中的端点。

`bus.idle_proxy_timeout` 控制最后一个下游解绑后，空闲代理连接保留多久。默认 2 秒，非正值使用默认值。
宽限期内重新绑定会取消断开。若下游经常在解绑后几秒内重新使用同一代理，可以设为 `5s`，代价是空闲连接占用更久。
重载配置只影响随后安排的回收，不改变已经排定的断开时间或重连退避。

`timer.message_timeout` 默认 8 秒。退避间隔可以超过消息有效期。端点按入队顺序检查超时，过期消息返回
`EN_ATBUS_ERR_NODE_TIMEOUT`。热重载缩短超时时间后，新消息可能先过期，等到队首才收到超时回调。
调用 `app::remove_endpoint()` 时，该端点的剩余消息收到 `EN_ATBUS_ERR_CLOSING`。
其他目标对同一物理节点的使用不受影响。
未就绪且无待发消息的业务句柄随端点空闲检查回收。没有使用者的物理记录保留到握手结束和退避期满。
可用 `bus.send_buffer_number` 和 `bus.send_buffer_size` 分别限制每个端点的待发消息数和数据字节数，零表示该项不限。

端点的生命周期必须限于所属 `app` 的生命周期内，包括通过 `atapp_endpoint::create()` 创建的独立端点。
转发请求和响应回调按引用接收 `sender`。`sender.name` 是字符串视图，`sender.remote` 是非持有指针。
回调需要在端点更名、移除或回调返回后继续使用这些数据时，应事先复制名称并持有端点强引用，或保存 ID 后重新查询端点。

调用 `add_connection_handle()` 可以把未关闭的句柄换绑到另一端点，保留原连接和就绪状态。旧端点的待发消息不会迁移。
换绑 atbus 句柄时，新端点的 ID 必须与句柄的目标 ID 相同。
换绑后重新验证新端点的路由。若已有待发消息，下一次唤醒会检查发送条件。
同一轮建连的各个地址和连接器共用一个句柄。连接器接管句柄后返回错误或提前关闭时，应在
`on_close_connection` 中清理本次连接的资源并释放句柄。若仍持有句柄，本轮停止尝试。
如果连接器在 `on_start_connect` 或 `on_close_connection` 中移除端点，本次发送返回
`EN_ATBUS_ERR_CLOSING`，不再尝试其他地址。

复用句柄前，框架只清空状态标志和私有数据。`on_destroy` 仅在句柄析构时执行。
如果回调依赖本次连接的资源，连接器应在清理时调用 `reset_on_destroy()` 注销回调。

自定义连接器可以重写 `atapp_connector_impl::reload()` 和 `tick()`，两者默认不执行操作。
总线初始化完成和运行中重载配置时，应用对每个已注册连接器调用一次 `reload()`。
每次 `app::tick()` 在首轮总线处理后、补发消息前调用一次各连接器的 `tick()`。没有绑定业务句柄的连接器也会收到调用。
回调期间新注册的连接器从下一次分发开始参与。

自定义连接器可以重写 `atapp_connector_impl::on_pending_messages_changed(atapp_endpoint &)`。
首条消息入队或补发、超时处理使队列清空时，端点为每个已绑定的自定义连接器实例调用一次该回调。
同一实例绑定多个句柄也只通知一次。需要在队列仍有消息时监听下一次成功入队，可调用
`endpoint.request_pending_message_notification()`，该请求只生效一次。在 `on_start_connect` 中订阅后，
如果重入发送成功入队，端点会在绑定成功后的下一次入队或首次唤醒时通知连接器，以先发生者为准。
如果直到首次唤醒仍未入队且队列为空，也会收到一次空队列通知。默认回调为空。
只绑定内置连接器的稳定连接不会在每次排空时收到通知。未就绪的 atbus 句柄通过 `kNotifyOnIdleTimeout`
订阅空闲超时通知。到达 GC 期限且队列为空时，连接器检查是否可以回收句柄。提前恢复就绪会取消该通知。
连接器可以通过 `on_prepare_send()` 在投递前检查失效的路由，默认实现为空。新增虚函数后需要重新编译使用方。
补发回调中再次调用同一端点的 `retry_pending_messages()` 会返回 0，由外层继续处理队列。
应用不允许重入 `tick()`。建连和消息补发的回调中也不能主动调用 `tick()` 推进事件循环。

### 端点和连接的异常巡检

应用使用单调时钟，从本轮结束开始等待 `timer.endpoint_leak_check_interval`，默认 30 分钟。
初始化和重载时，实际巡检间隔至少为以下期限中最长值的两倍。

- 端点空闲回收 `timer.endpoint_gc_timeout` 和消息超时 `timer.message_timeout`。
- 连接握手 `bus.first_idle_timeout`、拓扑丢失 `bus.lost_topology_timeout` 和最大重连间隔 `bus.reconnect_max_interval`。
- 空闲代理断开宽限期 `bus.idle_proxy_timeout`。

每个外层 `tick()` 最多检查 `timer.endpoint_leak_check_batch_size` 项，默认 30 项。
每批的时间预算由 `timer.endpoint_leak_check_batch_timeout` 控制，默认 16 毫秒。
每批至少检查一项，达到条数或时间上限后，剩余工作留到下一帧。单次释放及其同步回调执行完毕后才会检查耗时。
间隔或时间预算非正、批量为零时，对应配置使用默认值。重载配置保留已等待的时间和当前巡检进度。

巡检会补回待发消息和未到期 GC 缺失的唤醒记录，由正常流程处理补发、超时和回收。
拓扑丢失后，如果清理定时器缺失，巡检按原期限补回定时器，即使连接已就绪也会检查。
对于已到 GC 期限却缺少唤醒记录的端点、长期未使用的未就绪连接、没有下游的空闲纯代理和多余的定时器，
首次发现异常只做标记，连续两轮异常且期间没有访问，才记录警告并释放对应资源。

如果连续两轮在服务发现和拓扑中都查不到同一 ID，期间没有访问，也没有待发消息或下游依赖，
巡检会回收该 ID 的 atbus 连接和端点，即使连接仍为 Ready。其他连接器不受这条规则影响。
通过 ID 或名称查询端点、收发消息、更新服务发现或换绑连接会取消相关标记。巡检只读取服务发现与拓扑数据。

### 设置自定义命令行参数

```cpp
// ...

#include <sstream>

static int app_option_handler_echo(atfw::util::cli::callback_param params) {
    // 获取参数并输出到stdout
    std::stringstream ss;
    for (size_t i = 0; i < params.get_params_number(); ++i) {
        ss << " " << params[i]->to_cpp_string();
    }

    std::cout << "echo option: " << ss.str() << std::endl;
    return 0;
}

int main(int argc, char *argv[]) {
    atframework::atapp::app app;
    // ...
    // setup options, 自定义命令行参数是区分大小写的
    atfw::util::cli::cmd_option::ptr_type opt_mgr = app.get_option_manager();
    // show help and exit
    opt_mgr->bind_cmd("-echo", app_option_handler_echo)   // 当启动参数里带-echo时跳转进 app_option_handler_echo 函数
        ->set_help_msg("-echo [text]                           echo a message."); // 帮助文本，--help时显示，不执行这个就没有帮助信息

    // ...
    // run
    return app.run(uv_default_loop(), argc, (const char **)argv, nullptr);
}
```

### 设置自定义远程命令

```cpp
// ...
#include <sstream>

static int app_command_handler_echo(atfw::util::cli::callback_param params) {
    std::stringstream ss;
    for (size_t i = 0; i < params.get_params_number(); ++i) {
        ss << " " << params[i]->to_cpp_string();
    }

    WLOGINFO("echo commander:%s", ss.str().c_str());
    return 0;
}

int main(int argc, char *argv[]) {
    atframework::atapp::app app;
    // ... 
    // setup cmd, 自定义远程命令是不区分大小写的
    atfw::util::cli::cmd_option_ci::ptr_type cmgr = app.get_command_manager();
    cmgr->bind_cmd("echo", app_command_handler_echo)
        ->set_help_msg("echo       [messages...]                                    echo messages to log");

    // 然后就可以通过 [EXECUTABLE] -id ID --conf CONFIGURE_FILE run echo MESSAGES ... 来发送命令到正在运行的服务器进程了
    // ...

    // run
    return app.run(uv_default_loop(), argc, (const char **)argv, nullptr);
}
```

### 自定义模块

```cpp
// ...

// 自定义模块必需继承自atapp::module_impl
class echo_module : public atapp::module_impl {
public:
    virtual int init() {
        // 初始化时调用，整个app的生命周期只会调用一次
        // 初始化时这个调用再reload只会，这样保证再init的时候配置时可用的
        WLOGINFO("echo module init");
        return 0;
    };

    virtual int reload() {
        // 重新加载配置时调用
        WLOGINFO("echo module reload");
        return 0;
    }

    virtual int stop() {
        // app即将停止时调用，返回非0值表示需要异步回收数据，这时候等回收完成后需要手动再次调用atapp的stop函数
        WLOGINFO("echo module stop");
        return 0;
    }

    virtual int timeout() {
        // stop超时后调用，这个返回以后这个模块会被强制关闭
        WLOGINFO("echo module timeout");
        return 0;
    }

    virtual const char *name() const { 
        // 返回模块名，如果不重载会尝试使用C++ RTTI特性判定，但是RTTI生成的符号名称可能不是很易读
        return "echo_module"; 
    }

    virtual int tick() {
        // 每次tick的时候调用，tick间隔由配置文件指定，返回成功执行的任务数
        time_t cur_print = atfw::util::time::time_utility::get_sys_now() / 20;
        static time_t print_per_sec = cur_print;
        if (print_per_sec != cur_print) {
            WLOGINFO("echo module tick");
            print_per_sec = cur_print;
        }

        // 返回值大于0时，atapp会认为模块正忙，会很快再次调用tick
        // 这样可以阻止atapp进入sleep
        return 0;
    }
};

int main(int argc, char *argv[]) {
    atframework::atapp::app app;
    // ... 
    // setup module, 自定义模块必需是shared_ptr
    app.add_module(std::make_shared<echo_module>());
    // ...

    // run
    return app.run(uv_default_loop(), argc, (const char **)argv, nullptr);
}
```

**更多的细节请参照 [sample](sample)**

## Unix 子进程

使用新配置启动独立实例时，在父进程调用 `app.prepare_fork(atapp::app::fork_mode::exec_child, deadline)`。
已初始化且未进入停机的 app 会立即标记为已准备。action 可以仍在执行，新提交的任务、worker tick 和待发消息继续由父进程正常调度。
各 app 独立配对 prepare 和 finish，可由父进程的不同线程调用。重复 prepare 或无匹配 prepare 的 finish 返回
`EN_ATAPP_ERR_FORK_STATE`。进入 prepare 时若已到达 `std::chrono::system_clock` 截止时间，则返回 `EN_ATAPP_ERR_OPERATION_TIMEOUT`。

准备成功后立即 fork。父进程在 fork 成功、失败或取消时均须调用 `app.finish_fork()`。
父进程继续使用原节点的 PID、身份 hash 和随机数序列。
如果 fork 时还有其他线程，子进程在 exec 前只能调用异步信号安全的函数。可在父进程准备好当前程序的路径、
新配置的参数和环境；子进程处理 fd 和信号后直接 `execve()`，失败时使用 `_exit()`。
exec 保留子进程 PID。新程序创建自己的 app 和定时器，旧 app 的待发消息和定时回调继续由父进程处理。
新 app 正常停机时会继续推进定时器，直到模块停机完成或达到停机超时。
模块清理完成后，框架回收本实例的 bus 监听和连接，并在调用 finally 回调前将 bus 重置为未启动状态。
子分支应直接进入 exec 或 _exit，避免调用继承 app 的停机、事件循环和析构逻辑。
启动方负责关闭白名单之外的 fd，并为新实例配置独立的 ID、监听地址、PID 文件、日志和轮转别名。
`reinitialize_child` 模式和 Windows 的 fork 接口返回 `EN_ATAPP_ERR_FORK_UNSUPPORTED`。
`exec_child` 模式无需注册 `pthread_atfork` 回调。

主动移除 etcd keepalive 时，框架按原有键范围删除该注册分配的数据。正常停机撤销本实例的租约，升级停机时注册键由保留的租约管理。

## 本地 etcd 测试

部分单元测试（`atapp_etcd_cluster`、`atapp_etcd_module`）需要连接 etcd 服务。`ci/etcd/` 目录下提供了自动下载、启动和管理本地 etcd 的脚本。

### Windows (PowerShell)

```powershell
# 下载并启动 etcd（默认客户端端口 12379）
.\ci\etcd\setup-etcd.ps1 -Command start

# 设置环境变量，让单元测试发现 etcd
$env:ATAPP_UNIT_TEST_ETCD_HOST = "http://127.0.0.1:12379"

# 运行 etcd 相关测试
./atapp_unit_test.exe -r atapp_etcd_cluster
./atapp_unit_test.exe -r atapp_etcd_module

# 停止 etcd
.\ci\etcd\setup-etcd.ps1 -Command stop

# 完全清理（停止 + 删除二进制和数据）
.\ci\etcd\setup-etcd.ps1 -Command cleanup
```

### Linux / macOS (Bash)

```bash
bash ci/etcd/setup-etcd.sh start
export ATAPP_UNIT_TEST_ETCD_HOST="http://127.0.0.1:12379"
./atapp_unit_test -r atapp_etcd_cluster
./atapp_unit_test -r atapp_etcd_module
bash ci/etcd/setup-etcd.sh stop
```

### 可用命令

| 命令        | 说明                           |
| ----------- | ------------------------------ |
| `download`  | 仅下载 etcd 二进制             |
| `start`     | 下载（如需）并启动 etcd        |
| `stop`      | 停止 etcd                      |
| `cleanup`   | 停止并删除所有二进制和数据     |
| `status`    | 检查 etcd 运行状态和健康状况   |

### 可选参数

| 参数 (PS1)      | 参数 (sh)          | 默认值                  | 说明               |
| --------------- | ------------------ | ----------------------- | ------------------ |
| `-WorkDir`      | `--work-dir`       | `$TEMP/etcd-unit-test`  | 工作目录           |
| `-ClientPort`   | `--client-port`    | `12379`                 | 客户端监听端口     |
| `-PeerPort`     | `--peer-port`      | `12380`                 | 节点间通信端口     |
| `-EtcdVersion`  | `--etcd-version`   | `latest`                | etcd 版本号        |

如果已有 etcd 服务运行，只需设置环境变量 `ATAPP_UNIT_TEST_ETCD_HOST` 即可。未设置时 etcd 相关测试将被跳过。
