# Bambu Bridge — 跨平台 Bambu 网络插件封装进程

把 Bambu 网络插件封装成**一个独立进程**，通过 **HTTP/REST JSON** 和 **stdio JSON-RPC** 对外提供接口。GitHub Actions 的 Windows x64 和 Linux x64 产物已随包提供 Open Bamboo Networking 插件。

完整接口见 **[docs/API.md](docs/API.md)**，RPC 参数见 **[docs/RPC.md](docs/RPC.md)**，摄像头见 **[docs/CAMERA.md](docs/CAMERA.md)**，AMS 见 **[docs/AMS.md](docs/AMS.md)**。

```
 [agent / 应用 / LLM]
        │  HTTP JSON 或 stdio JSON-RPC
        ▼
 ┌───────────────────────────┐
 │      bambu-bridge 进程      │
 │  (标准 C++17, 跨平台)      │
 │  main.cpp + bridge.cpp     │
 └─────────────┬─────────────┘
        │ dlopen / LoadLibrary  (C++ ABI 转接)
        ▼
 ┌───────────────────────────┐
 │  bambu_networking(.so/.dll)│  ← Open Bambu Networking
 │  + BambuSource + live555 … │
 └───────────────────────────┘
```

---

## 重要：ABI 前提（必须读）

这个插件导出的函数**符号是 C 风格**（`bambu_network_*`，名字可用 `dlsym`/`GetProcAddress` 拿到），但**函数签名用了 C++ 类型**（`std::string`、`std::map`、`std::function` 回调），因此**桥必须用与插件相同的 C++ ABI 编译**：

| 平台 | 插件 | 桥用什么编译 | 能否工作 |
|------|------|-------------|---------|
| **Linux** | `libbambu_networking.so`（GCC/Clang 构建） | **g++ / clang++（libstdc++）** | ✅ 正常 |
| **Windows** | `bambu_networking.dll`（MSVC 构建） | **必须用 MSVC (cl.exe)** | ✅ 正常 |
| **Windows** | `bambu_networking.dll`（MSVC 构建） | **MinGW g++（w64devkit）** | ❌ **C++ ABI 不兼容，跨边界调用会崩/失败** |

- **Linux 上：直接用这个工程 `build.sh`，没问题。** 这是主力平台。
- **Windows 上：请用 MSVC 编译**（见下文 MSVC 说明）。`build.bat` 用的是 MinGW g++，**只能编译出框架**，但调用插件会因 ABI 不匹配而失败——它存在是为了方便你验证能编译，不代表能调通 Windows DLL。

---

## 目录结构

```
bambu-bridge/
├── CMakeLists.txt            # CMake 构建（跨平台）
├── build.sh                  # Linux/macOS g++/clang 一键构建
├── build.bat                 # Windows MinGW g++ 构建（框架可编译，见 ABI 警告）
├── build.ps1                 # （可选）Windows PowerShell 版构建
├── examples/
│   ├── python_example.py     # 通过 HTTP 调用
│   └── node_example.mjs      # 通过 HTTP 调用 (Node)
├── include/
│   └── bambu_abi.hpp         # 插件 C++ ABI 函数指针表（从 OrcaSlicer 提取）
└── src/
    ├── bridge.hpp/.cpp       # 核心：加载插件 + ABI 转接 + 方法封装
    ├── plugin_loader.hpp/.cpp# dlopen / LoadLibrary 跨平台加载
    ├── json.hpp/.cpp         # 自包含精简 JSON 序列化/解析
    ├── rpc_handler.hpp/.cpp  # 共用请求分发（method → bridge 方法）
    ├── stdio_transport.hpp/.cpp # stdio JSON-RPC 传输
    ├── http_server.hpp/.cpp # 极简 HTTP/REST + SSE 服务器
    └── main.cpp              # 入口：参数解析 + 双传输入口
```

---

## 构建

截图编解码使用静态链接的 OpenH264 和 libjpeg-turbo，只在编译时安装；运行不需要 FFmpeg 或额外的编解码库。

### Linux / macOS（用 g++）

```bash
# Debian / Ubuntu
sudo apt install g++ cmake pkg-config libopenh264-dev libjpeg-dev
# macOS: brew install cmake pkg-config openh264 jpeg-turbo
./build.sh                     # 产物 build/bambu-bridge
# 或用 CMake
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target bambu-bridge
```

### Windows（必须 MSVC）

在 VS 开发者命令行中，用 vcpkg 的 `x64-windows-static-md` 构建（编解码器静态链接，MSVC 运行库保持动态链接以兼容插件）。先设置 `VCPKG_ROOT` 为 vcpkg 安装目录：

```bat
"%VCPKG_ROOT%\vcpkg.exe" install openh264:x64-windows-static-md libjpeg-turbo:x64-windows-static-md
cmake -S . -B build_msvc -A x64 -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%/scripts/buildsystems/vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build_msvc --config Release --target bambu-bridge
if not exist build mkdir build
copy /Y build_msvc\Release\bambu-bridge.exe build\bambu-bridge.exe
```

MinGW 仅供验证编译：设置 `CODEC_PREFIX` 为含有 `include` 和静态库 `lib/libopenh264.a`、`lib/libjpeg.a` 的 MinGW 安装前缀，再运行 `build.bat`。MinGW 产物不能调用 MSVC 构建的 Bambu 插件。

This software is based in part on the work of the Independent JPEG Group.

---

## 运行

从 GitHub Actions 下载对应平台的产物，解开外层 artifact 及内层 `.zip`（Windows）或 `.tar.gz`（Linux）。保留可执行文件旁的 `plugins/`；启动脚本会传入随包插件目录，无需另装插件或手填 `--plugin-dir`。

Windows x64：

```bat
run.bat
```

`run.bat` 和 `./run.sh` 默认在端口 `8080` 启动 HTTP，同时提供 Streamable HTTP MCP：`http://127.0.0.1:8080/mcp`。启动日志会打印实际地址。用 `--http 8081` 换端口，或用 `--http 0 --stdio` 只开旧版 stdio。从源码构建时，`run.bat` 也可使用源码目录下的 `open_bambu_networking_plugin`。

Linux x64：

```bash
./run.sh --country CN
```

需要替换插件或直接调用可执行文件时，传入 `--plugin-dir <目录>`。随包插件固定为 Open Bamboo Networking `v0.2.65`，包含 `BambuSource`、`live555`、AGPL 许可和对应源码链接（`plugins/SOURCE.txt`）。

**云连接**：随包的 `plugins/obn.conf` 设置 `block_cloud = 0`。Bridge 只在用户配置文件不存在时复制该默认值，不覆盖已有配置。已有安装如需允许云连接，将配置目录（`--config-dir`，Windows 默认 `%APPDATA%\bambu-bridge`，Linux 默认 `~/bambu-bridge`）中的 `obn.conf` 改为 `block_cloud = 0` 后重启。若要阻止云连接，设为 `1`。允许云连接不等于已登录；`--country` 要和账号区域匹配。

### Docker / GHCR

[容器工作流](.github/workflows/container.yml) 构建 `linux/amd64` 镜像，内含 Bridge、网络插件和相机编解码器。PR 只构建和验证；默认分支推送 `latest`，`v*` Git 标签推送同名镜像标签，两者还会发布 `sha-<完整提交 SHA>`。

```bash
docker run -d --name bambu-bridge --network host \
  -v bambu-bridge-data:/data ghcr.io/dreamkaka/bambu-bridge:latest
```

在宿主机访问 `http://127.0.0.1:8080/login` 登录，MCP 客户端填 `http://127.0.0.1:8080/mcp`。镜像仅绑定回环地址，使用 `--network host`，不需要也不要加 `-p`。Linux Docker 原生支持；Docker Desktop 需 4.34 或更新版本并启用 **Host networking**。命名卷会保留配置和登录态。GHCR 包若设为私有，拉取前需 `docker login ghcr.io`。

---

完整字段、返回值、事件 payload、登录与控制顺序见 [docs/API.md](docs/API.md)。

WebUI 概览的设备选择和连接状态位于导航栏右侧。宽度达到 1440 px 时，左栏显示画面与作业，中栏显示工具头、温控和耗材，右栏显示 Bridge、调用方和事件；1024–1439 px 时右栏移到底部，更窄时先显示作业。设备数来自 MQTT 就绪列表，不是接入 Bridge 的应用数。

WebUI 在切换深浅主题、点击控件、换页和开合对话框时提供短动效。工具头夹取与归架的动效只由当前设备确认的遥测触发。系统启用「减少动态效果」时直接显示最终状态。

H3C 的完整 `pushall` 上报里，喷嘴列表位于 `payload.print.device.nozzle.info[]`，腔温位于 `device.ctc.info.temp`，风道部件位于 `device.airduct.parts[]`（后两项相对 `payload.print`）。概览按上报槽位展示，不依靠机型名称推算数量。

## 协议

### HTTP 端点

| 方法/路径 | 说明 |
|-----------|------|
| `POST /rpc` | body：`{"method":"...","params":{...}}` → `{"ok":true,"result":...}` 或 `{"ok":false,"error":"..."}` |
| `POST /api/<method>` | REST 简写，body 即 params。`pushall`/`pause` 等默认等待打印机 `payload` 后返回 |
| `GET  /health` | `{"ok":true,"version":"...","loaded":true,"agent_ready":true,"logged_in":false}` |
| `GET  /login` | 302 跳转到 Bambu 账号登录页 |
| `GET  /login-url` | 返回登录 URL JSON |
| `GET  /sign-in/callback` | OAuth ticket 回调，完成 `login_with_ticket` |
| `GET /events` | SSE 事件流，推送插件异步事件（MQTT 消息、登录态、进度） |
| `GET /camera.ts?dev_id=` | BambuSource 转 MPEG-TS 直播，VLC / ffmpeg / mpegts.js 可播 |
| `GET /camera.html?dev_id=` | 浏览器预览页 |
| `GET /camera.jpg?dev_id=` | 拍摄一帧并返回 JPEG，无需 FFmpeg（[相机文档](docs/CAMERA.md)） |

### stdio JSON-RPC

- 一行一个请求：`{"method":"...","params":{...}}`
- 一行一个响应：`{"ok":true,"result":...}` 或 `{"ok":false,"error":"..."}`
- 异步事件：`{"event":"...","payload":{...}}`（客户端靠是否有 `event` 键区分）

### MCP（Streamable HTTP / stdio）

启动 Bridge 的 HTTP 服务（打包版直接运行 `run.bat` 或 `./run.sh`），在同一台机器的 MCP 客户端中选择 **Streamable HTTP**，地址填写 `http://127.0.0.1:8080/mcp`。用现有的 `http://127.0.0.1:8080/login` 登录即可，MCP 共享同一进程的登录态，无需另填 `--config-dir` 或 `--plugin-dir`。`/events` 仍是打印机事件流，不是 MCP 地址。

也可继续使用本地 stdio 模式。把下面的绝对路径换成自己的可执行文件和随包 `plugins` 目录（Windows 可使用 `C:/.../bambu-bridge.exe`）：

```json
{
  "mcpServers": {
    "bambu-bridge": {
      "command": "/absolute/path/bambu-bridge",
      "args": ["--mcp", "--plugin-dir", "/absolute/path/plugins"]
    }
  }
}
```

两种传输默认都提供 Bridge 状态、设备列表、打印机状态、固件版本、JPEG 截图，以及打印机存储的文件列表、缩略图和下载。下载保存到 Bridge 主机并返回本机路径。需要暂停、恢复、停止打印或永久删除打印机文件时，在启动参数中添加 `--mcp-enable-control`；文件删除调用还须显式传入 `confirm: true`。

使用 stdio 时，可在同一系统用户下复用先前 HTTP 登录的默认配置目录；只有登录时指定过自定义目录或非默认区域，才需要在 stdio 参数中沿用。完整参数见 [API 文档](docs/API.md#mcpstdio)。

#### 可选：切片与提交打印

在 Bridge 主机准备 Python 3.10+、Bambu Studio CLI 和**同一版本**的 `resources/profiles`。分发包仅附带 `bambu_slice.py` 与 [Agent Skill](skills/bambu-bridge-print/SKILL.md)，不安装 Python/Studio。Linux 需提供 Studio 可用的显示环境（如 `xvfb-run -a`）；容器默认不启用。

配置文件为 UTF-8 JSON，路径使用绝对路径。示例（把序列号、机型、路径和 LAN 配置换成实际值）：

```json
{
  "python": "/usr/bin/python3",
  "helper": "/opt/bambu-bridge/bambu_slice.py",
  "studio": "/opt/BambuStudio/bambu-studio",
  "profiles": "/opt/BambuStudio/resources/profiles",
  "inbox": "/srv/bambu/inbox",
  "allow_cloud_presets": false,
  "printers": {
    "MY_SERIAL": {
      "machine": "Bambu Lab A1 mini 0.4 nozzle",
      "cloud": true,
      "lan": {"dev_ip": "192.0.2.10", "access_code_env": "BAMBU_LAN_CODE", "storage": "ftps"}
    }
  }
}
```

可省略 `lan`；设 `cloud:false` 则须配置 `lan`。`machine` 是官方预设精确名称，绑定单喷嘴与实际流量类型。LAN 访问码由管理员在 Bridge 的运行环境设置，不写入 JSON。可选 `user_presets` 指向含 `process/`、`filament/` 的只读导出目录；`allow_cloud_presets` 独立控制当前已登录账号的私有预设同步。可选 `work_dir` 是已存在的私有目录；Windows 上如果包路径不能无损转成本机 ANSI，选择 ASCII 路径后重启。

```sh
bambu-bridge --plugin-dir <dir> --slicer-config <file> --http 8080 --no-stdio
```

HTTP 自动绑定回环，或使用 `--mcp` 替换 HTTP 参数。省略 `--slicer-config` 不探测且不注册切片工具。只将可信文件交接到 `inbox`：Studio 项目可带机器 G-code，不是单纯的几何文件；不要将该目录用作匿名上传。工具只接收相对路径，拒绝预切片的包。STL 必须显式选工艺、耗材和盘面；3MF 使用 `list_3mf_plates` 的原盘号并保留项目设置。

作业和预设缓存仅留在当前进程；最多 8 个作业，`ready` 或终态保留 30 分钟。`sliced_job_status` 返回切片摘要，不验证实际装料或设备是否空闲。提交另需 `--mcp-enable-control`、匹配的插件和本次确认；Cloud 会上传打印包，LAN 不自动跨线。`submitted` 表示插件受理，尚不代表已开始打印；失败后先查设备，不自动重发。

`match_slicer_ams({dev_id})` 可在切片前列出已装 AMS 料卷匹配的耗材预设；`match_slicer_ams({job_id})` 比较已切片模型的耗材和颜色与候选槽位。未传 `inventory` 时只读已登录、允许 Cloud 的设备报告；LAN-only 或无可用报告时可传用户核对的 `inventory:[{"slot":2,"type":"PLA","color":"#0000FF"}]`，颜色和 `filament_id` 可省略。结果是候选，不会更改切片文件、槽位设置或提交打印。确认时应说明拟用槽位的实际颜色、异色替换和缺料，不以同色代替材质检查。

---

## 方法清单（`method` → 功能）

进程启动时会自动 `init_agent()`（create → config/log/cert → 回调 → start → discovery）。RPC 一律返回 `{ok, result}`。

### 生命周期
- `init_agent`、`create_agent`、`destroy_agent`、`version`、`status`
- `set_country_code`、`set_config_dir`、`set_cert_file`、`init_log`、`start`

### 登录 / 云端连接
- `login_with_ticket`、`change_user`
- `connect_server`、`is_server_connected`、`refresh_connection`
- `is_user_login`、`user_logout`
- `get_user_id`、`get_user_name`、`get_user_avatar`、`get_user_nickname`
- `get_bambulab_host`、`get_login_url`、`get_user_selected_machine`、`set_user_selected_machine`
- `get_studio_info_url`、`get_my_token`、`get_my_profile`

### 订阅 / MQTT（云端）
- `start_subscribe`、`stop_subscribe`、`add_subscribe`、`del_subscribe`
- `send_message`（云端 MQTT）
- `send_message_to_printer`（局域网，插件签名）
- `printer_command`、`pushall`、`pause`、`resume`、`stop`

### 打印机
- `connect_printer`、`disconnect_printer`、`start_discovery`、`install_device_cert`

### 云端读取 / 任务
- `list_printers` / `get_user_print_info`、`get_user_tasks`、`get_printer_firmware`
- `get_slice_info`、`get_subtask_info`、`get_camera_url`、`get_model_mall_detail_url`

### 打印
- `start_print`、`start_local_print`

---

## 调用示例

### Python（HTTP）

```python
import requests, json
BASE = "http://127.0.0.1:8080"

def rpc(method, params=None):
    r = requests.post(BASE+"/rpc", json={"method": method, "params": params or {}})
    return r.json()

print(rpc("version"))
print(rpc("create_agent", {"log_dir": "/tmp"}))
print(rpc("set_country_code", {"country_code": "CN"}))
print(rpc("connect_server"))
print(rpc("add_subscribe", {"dev_list": ["22E8BJ630901079"]}))
# 发命令（插件内部带签名，解决 mqtt verify failed 问题）
print(rpc("send_message_to_printer", {
    "dev_id": "22E8BJ630901079",
    "json_str": json.dumps({"pushing": {"sequence_id":"0","command":"pushall"}}),
    "qos": 0, "flag": 0,
}))
```

### 远程 curl

```bash
curl -s -X POST http://127.0.0.1:8080/rpc \
  -H 'Content-Type: application/json' \
  -d '{"method":"version","params":{}}'

curl -s -X POST http://127.0.0.1:8080/rpc \
  -H 'Content-Type: application/json' \
  -d '{"method":"send_message_to_printer","params":{"dev_id":"22E8BJ630901079","json_str":"{\"pushing\":{\"sequence_id\":\"0\",\"command\":\"pushall\"}}","qos":0,"flag":0}}'
```

---

## 实现要点

- **无第三方依赖**：JSON 和 HTTP 服务器都是自实现，跨平台，`g++`/`MSVC` 都能编译。
- **事件驱动**：插件回调（`OnUserLoginFn`、`OnUpdateStatusFn`、`OnMessageFn` 等）在 `bridge.cpp` 里转成 `Json`，通过 `EventSink` 推到 HTTP `/events`（SSE）或 stdio 事件行。
- **ABI 转接**：`bambu_abi.hpp` 严格来自 OrcaSlicer 的 `BBLNetworkPlugin.hpp`，函数指针用 `dlsym`/`GetProcAddress` 解析，用 `std::function`/`std::string` 构造插件期望的回调/参数。

---

## 已知限制 / 注意

1. **Windows + MinGW 不能调板（ABI）**：见开头。Windows 需 MSVC。
2. **视频流（BRTC）**：插件内 `bambu_network_get_camera_url_for_golive` 已封装，但 BRTC 协商逻辑在闭源插件内部；本桥只是转发它返回的 URL，本身不实现 WebRTC 协商。
3. **完整端点仍在扩展中**：当前实现覆盖了控制命令、订阅、登录、任务、打印。部分高级端点（如 `start_publish`、`start_sdcard_print`、tracking、rating 等）未全部封装，可作为后续补充。
4. **插件依赖**：保留 `open_bambu_networking_plugin/bin/<平台>` 内的同版伴随库，尤其是摄像头需要的 `BambuSource` 和 `live555`。
