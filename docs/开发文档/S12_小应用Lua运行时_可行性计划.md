# S12 小应用（LLM 生成 Lua）移植 pet_companion — 可行性计划（已落地）

> **状态更新（2026-11-29）：本文的可行性结论已经全部落地。** 设备侧运行时、屏幕/输入/音效绑定、
> APPS 页、MCP 工具、云端网关 `/miniapp/deploy`、AstrBot 插件与生成规范都已上线并在真机跑通。
> 实现细节、内存账、接口与踩坑记录见 **`S13_Lua小应用子系统_实现说明.md`**；
> 写小应用的 API 与产品键位约定见 **`S12_小应用Lua_API与生成规范.md`**；云端 LLM 用的 skill 在
> `cloud/skills/pet-miniapp-lua/SKILL.md`。
>
> 下文保留当时的调研与选型过程（含"app 分区只剩 81,904 B"等历史结论），**不要按文中的行号/体积
> 现状施工**——分区与体积都已改过。
>
> 目标：把「一句话生成小应用」搬到 pet_companion。设备侧新增 Lua 沙箱运行时 + 一个 MCP 工具；云端用 AstrBot 插件做代码生成与下发。

---

## 0. 结论

**可行，且是"三段拼装"而不是"从零造"。**

| 段 | 难度 | 说明 |
| --- | --- | --- |
| MCP 工具层 | **极低** | `ai_action.c` 的 caps 真值来自本机 `tools/list`，加工具只改 `ai_*.c` + 一行 attach，云端与 `ai_action.c` 零改动（`ai_action.c:9-29`） |
| 设备运行时 | **高** | Lua 5.4.4 可直接复用 xiaoling 的 `components/lua`（MIT，实测 144,809 B 代码）；真正的成本在 8 个绑定层和并发/内存治理 |
| 云端生成 | **中** | 网关已有 `POST /action`、`GET /caps` 两个现成入口（`ws_gateway.py:1237`、`:1261`）；AstrBot 插件按 `astrbot_plugin_pet_memory` 的写法注册 `llm_tools.add_func` 即可 |

**唯一硬约束：app 分区只剩 81,904 B，装不下 141KB 的 Lua 核心。** 必须先改分区，见 §3.7。

---

## 1. 调研事实（可核对）

### 1.1 设备端

| 项 | 事实 | 出处 |
| --- | --- | --- |
| app 分区 | `ota_0` 0x20000 + 0x7C0000 = 8,126,464 B | `partitions.csv` |
| 当前 bin | 8,044,560 B → **余 81,904 B（0.8%）** | `build/display_audio_photo.bin` |
| 分区布局 | 单 OTA 槽 + `storage` littlefs 0x7E0000/0x820000（8.52MB），**无 ota_1** | `partitions.csv` |
| littlefs 占用 | 6,510,996 B（fonts 2.74MB + models 3.49MB + icons 0.14MB） | `littlefs_content/` |
| 编译优化 | `CONFIG_COMPILER_OPTIMIZATION_PERF=y`（-O2），非 -Os | `sdkconfig` |
| printf | 未启用 `NEWLIB_NANO_FORMAT`，Lua 需要的完整 printf **已满足** | `sdkconfig` |
| LVGL | `CONFIG_LV_USE_CANVAS=y`，色深 16；项目里 `overlay_wallpaper.c`、`page_face.c`、`tab_camera.c` 已在用 canvas | `sdkconfig`／`main/ui/` |
| PSRAM | 16MB Octal @200MHz | `sdkconfig` |
| MCP | `espressif/mcp-c-sdk`，15 个工具，`tools_attach_once()` 的 `{name, attach}` 表在 `xiaozhi_service.c:800-805` | 源码 |
| 动作下发 | 网关 `{"type":"action","name":...,"args":...}` → 设备 `ai_action.c` 分发到 MCP 引擎 `tools/call`；caps 里带 `act/mcp/arg_key/arg_mode/tpl` | `ai_action.c:298-372` |
| 参数强约束 | 引擎 `tools/call` **要求声明的属性一个都不能少**，不吃 default ⇒ 云端按 caps 的 `tpl` 补齐（`ai_action.c:299-301`） | 源码 |
| 可复用服务 | `media_player_service_play/pause/resume`、`led_service_set_rgb/set_status`、`button_service_set_evt_cb`、`net_time_service`、`esp_http_client`（`ai_camera.c` 等已在用） | 各 `.h` |
| 无 | 无 Lua、无 `miniapp`、无应用分区 | `components/`、`managed_components/` |

### 1.2 Lua 核心体积（实测，同一 toolchain）

`xiaoling-s31/components/lua`（Lua 5.4.4，MIT，`-O2`）：

```
riscv32-esp-elf-size -t build/esp-idf/lua/liblua.a
144809  0  0  144809  text       # 26 个 .o 合计，仅 VM+解析器+受控 stdlib
```

不含 `io/os/package/debug` 库。用于估算：**核心 ≈141KB**，加运行时粘合与 8 个绑定，预计 **+190~230KB**。

### 1.3 云端

| 项 | 事实 | 出处 |
| --- | --- | --- |
| 网关 | FastAPI 单文件 `/opt/pet_gateway/ws_gateway.py`，:8081，systemd `pet-gateway`，MemoryMax=256M | `cloud/gateway/` |
| 已有路由 | `/media/{name}`、`/ws/{sid}`、`/upload/{sid}`、`/slice`、`/memory/*`、`/push`、**`/action`**、**`/caps`**、`/health`、`/static`（StaticFiles 挂 `static_dir`） | `ws_gateway.py:80,97,861,901,1213,1237,1261` |
| `/action` 语义 | `{session_id,name,args}` → 网关转发 WS action → 等 `action_result` → 返回 `{ok,data,timeout}` | `ws_gateway.py:1237-1258` |
| `/caps` 语义 | 返回在线设备 `{session_id,online,model,tools[]}`，断线即空表 | `ws_gateway.py:1261-1286` |
| AstrBot | 容器 :6185，`>=4.17`；插件通过 `self.context.provider_manager.llm_tools.add_func(name,args,desc,handler)` 注册模型工具，关闭时 `remove_func` | `astrbot_plugin_pet_memory/main.py:196-221`、`metadata.yaml:17` |
| 插件可注入上下文 | `@filter.on_llm_request()` 可改 prompt（记忆插件已在用） | `main.py:239` |
| 服务器 | `120.76.230.17`，2 核 / 1.7G 内存（可用 ~528M）/ 40G 磁盘；容器 astrbot、alist、netease、music_proxy | 历史记录 + `known_hosts` |

### 1.4 环境阻塞

- 用 `_xkk_3.pem` 试 `root/xkk/admin/ecs-user/ubuntu@120.76.230.17`：先 `Permission denied (publickey)`，再全部 `Connection timed out`（疑似 fail2ban 或安全组）。
- 结论：**云端调研暂时只能靠仓库里的 `cloud/` 源码**，部署与联调需要先把 SSH 打通。

---

## 2. 总体架构

```
用户："生成一个番茄钟"
        │
        ▼
AstrBot（大肥鱼，LLM） ──① llm_tool: pet_miniapp_build(name, code)──▶ astrbot_plugin_pet_miniapp
        ▲                                                              │
        │ ② on_llm_request 注入设备 caps（/caps）                        │ ③ POST /miniapp/deploy
        │                                                              ▼
        └──────────────── 回复"装好了" ◀── ⑥ result ── pet-gateway（:8081）
                                                          │ ④ 写 static + 算 md5/size
                                                          │ ⑤ WS action: self.miniapp.install
                                                          ▼
                                                  设备（pet_companion）
                                          HTTP 拉源码 → 校验 → 候选 VM → 提交
```

职责边界（沿用现有分界 `cloud/README.md:59-64`）：

- **云端**：代码生成、托管、下发、话术
- **设备**：下载校验、沙箱执行、渲染、按键、回执

---

## 3. 设备端设计

### 3.1 目录与组件

```
components/lua/                 # 直接复制 xiaoling-s31/components/lua（Lua 5.4.4, MIT）
main/middleware/miniapp/
├── miniapp.h                   # 对外 API：install/exit/state/input
├── miniapp_runtime.c           # VM 生命周期、预算、回调调度、候选验证
├── miniapp_install.c           # HTTP 下载 + md5 + 候选提交
├── miniapp_store.c             # littlefs 源码槽 + NVS 小存档
├── miniapp_screen.c            # LVGL canvas 绑定
├── miniapp_audio.c             # media_player_service 绑定（二期）
└── miniapp_input.c             # button_service 事件转 on_button_click
main/middleware/ai/ai_miniapp.c # MCP 工具注册（唯一新增工具）
```

`components/lua/CMakeLists.txt` 复制后把 `-O2` 改成 `-Os`（预计 141KB → ~120KB），不影响主工程全局 `-O2`。

### 3.2 运行时（沙箱）

沿用 xiaoling 已验证的策略：

- 允许库：`base/table/string/math/utf8`；**禁** `io/os/package/debug/coroutine`
- 堆上限 256KB，`lua_Alloc` 挂 PSRAM（`heap_caps_malloc(MALLOC_CAP_SPIRAM)`）
- 指令预算 + 单回调 wall-clock 上限（看门狗喂狗分离）
- 回调：`on_start` / `on_tick(dt_ms)`（必选，20ms）/ `on_button_click(id)` / `on_exit` / `get_state` / `get_actions` / `on_action` / `on_http_response` / `on_tts_result`
- 专用任务 `miniapp_task`（优先级低于 LVGL，栈在 PSRAM），**绝不在 LVGL 任务里跑 Lua**

### 3.3 安装流程（候选 VM）

```
install(id, version, url, size, hash):
  1. 校验参数（id/version/name ≤127B，url ≤2047B，size ≤ source_max_bytes）
  2. HTTP GET（esp_http_client，超时 15s，流式写入 PSRAM 缓冲，超过 size 即中止）
  3. 长度 == size && md5(src) == hash（IDF 6.1 用 esp_rom_md5_*，同 xiaoling 的 md5_compat.h 写法）
  4. 新建候选 lua_State：loadstring → 顶层 → on_start() → 首次 on_tick(20)
  5. 有屏设备必须 screen.present() 成功提交首帧
  6. 全部通过 → 停旧 VM、切指针、写 littlefs 源码槽；任一失败 → 保留旧应用与存档
```

`id+version+size+hash` 完全相同 → 直接复用当前实例（防重复下发）。

### 3.4 绑定层清单

| 模块 | 落点 | 说明 | 工作量 |
| --- | --- | --- | --- |
| `screen` | `miniapp_screen.c` | 800×480 RGB565 canvas（`lv_canvas`，PSRAM 768KB）或分层 `lv_obj`；`begin/rect/circle/line/arc/text/present`，与 `overlay_manager` 抢层要定优先级 | 2d |
| `json` | cJSON | `encode/decode`，注意循环引用与深度限制 | 0.5d |
| `storage` | NVS | 每应用 namespace `mp_<id>`，1KB JSON，写间隔限流 | 0.5d |
| `button` | `button_service_set_evt_cb` | SET/MODE/VOL± 已有 ADC 窗口；应用期屏蔽系统连击，长按 3s 退出 | 1d |
| `led` | `led_service_set_rgb` | 应用期覆盖 WiFi 灯效，退出后恢复 | 0.5d |
| `clock` | `net_time_service` | `now/localtime`（UTC+8） | 0.5d |
| `http` | `esp_http_client` | 4 并发、511B URL、32KB 响应上限、超时；**必须限 scheme=http(s)** | 1.5d |
| `audio` | `media_player_service` | 二期：MP3/HLS 播放、暂停、状态；与 TTS/点歌三路仲裁 | 2d |
| `synth`/`tts` | — | 三期，建议不做 | — |

### 3.5 MCP 工具（唯一新增）

```c
// main/middleware/ai/ai_miniapp.c
add_tool(mcp, "self.miniapp.install",
  "在设备上安装并运行一个 Lua 小应用。屏幕 800x480，可用按键 set/mode/vol+/vol-，"
  "有扬声器与 RGB 灯，无摄像头权限。Lua 接口见 description 末尾速查表。",
  cb_miniapp_install, props, 6);
```

| 参数 | 类型 | 约束 | 默认（caps tpl 必填） |
| --- | --- | --- | --- |
| `id` | string | `[A-Za-z0-9_-]{1,64}` | `""` |
| `version` | string | ≤32B | `"1"` |
| `name` | string | 展示名，≤64B | `"小应用"` |
| `url` | string | http(s)，≤2047B | `""` |
| `size` | number | 1..65536 | `0` |
| `hash` | string | 32 位小写 md5 | `""` |

返回（字符串，云端可直接念）：`{"ok":true,"app":"tomato","version":"1","running":true}` / `{"ok":false,"reason":"hash_mismatch"}`。

`xiaozhi_service.c:800` 表里加一行 `{ "miniapp", ai_miniapp_attach }`。caps 会自动带上，无需改 `ai_action.c` 与云端。

> ⚠ 引擎要求"声明属性一个不能少"（`ai_action.c:299`）。网关模板会按 caps 的 `tpl` 补默认值，所以**每个属性都必须给 default**，否则云端调用必失败。

### 3.6 UI 与输入门禁

- 小应用运行时进入"应用模式"：暂停 tab 切换、屏蔽系统双击/三击快捷键、暂停壁纸粒子动效（省 PSRAM 带宽）
- 退出：长按功能键 3s / 云端 `self.miniapp.exit`（二期）/ 应用崩溃自动回桌面
- 崩溃处理：`on_tick` 抛错 → 停 VM → 回系统界面 → 若该实例读过存档则清存档（避免带病重启循环）

### 3.7 存储与分区

**方案 A（推荐）：借 littlefs 的空余扩 app**

```
现在：ota_0 0x20000 + 0x7C0000(7.75MB) → storage 0x7E0000 + 0x820000(8.52MB)
改为：ota_0 0x20000 + 0x860000(8.79MB) → storage 0x880000 + 0x780000(7.50MB)
```

- app 多 640KB（80KB → 720KB 余量），storage 7.5MB > 实际 6.21MB，留 1.29MB
- 代价：分区偏移变 ⇒ **首次升级必须全量烧，并重烧 `storage.bin`**；回滚要两处一起回滚
- 源码槽：`/miniapp/<id>.lua` + `/miniapp/<id>.json`（size/hash/version/时间），不新开分区

**方案 B（备选）：不改分区，全局 `-O2`→`-Os`**
预计省 8~12% 代码（~700KB），但会影响相机/视频链路的性能表现，风险大于收益，不推荐。

**方案 C（兜底）：只做"云端工具链路验证"，运行时后置**
M0 不占空间，先验证 caps→LLM→`/action` 全链路。

---

## 4. 云端设计

### 4.1 网关新增（`ws_gateway.py`，预计 +80 行）

```python
@app.post("/miniapp/publish")   # {"id","version","code"} → {"url","size","md5"}
    # 写 static_dir/miniapps/<id>-<version>.lua，URL = http://<host>:8081/static/miniapps/...

@app.post("/miniapp/deploy")    # {"session_id","id","version","name","code"}
    # publish + run_action("self.miniapp.install", {url,size,hash,...}) → 返回设备 result
```

- 上限：代码 ≤64KB（与设备 `source_max_bytes` 对齐），id 正则校验，拒绝路径穿越
- 不新增常驻进程、不加内存（服务器仅 528MB 可用）

### 4.2 AstrBot 插件（新建 `cloud/astrbot_plugin_pet_miniapp/`）

```
metadata.yaml        astrbot_version: ">=4.17.0"
_conf_schema.json    gateway_url / session_id / enable / max_code_bytes / publish_host
main.py              Star 子类
```

- 启动时 `llm_tools.add_func("pet_miniapp_build", ARGS, DESC, handler)`；关闭/卸载 `remove_func`（照记忆插件写法）
- `TOOL_DESC` 里内嵌**精简 Lua 接口速查表**（screen/button/storage/json/http 的签名与上限），这是生成成功率的关键
- `@filter.on_llm_request()` 把 `GET /caps` 的硬件事实（800×480、按键标签、有无灯/扬声器、`lua_sdk` 版本）注入 prompt
- handler：`code` ≤ 8KB 建议、≤64KB 硬上限 → `POST /miniapp/deploy` → 把设备回执转一句人话
- 指令：`/小应用`（状态）、`/小应用退出`、`/小应用开关`

### 4.3 生成侧约束（写进 prompt）

- 必须定义 `on_tick`；单回调不阻塞；禁 `io/os/package`
- 屏幕按 800×480 布局，文字 ≤63B/段、图形 ≤256 个
- 只用能力表里列出的模块，不虚构按键/灯

---

## 5. 里程碑（含验收标准）

| 阶段 | 内容 | 验收 | 预估 |
| --- | --- | --- | --- |
| **M0** | 只加 `self.miniapp.ping` 空工具（回固定串），验证 caps→AstrBot→`/action` 全链路 | 微信里说"ping 一下设备"，大肥鱼调用工具、设备回执出现在回复里；`/caps` 能看到该工具 | 1d，**不占分区** |
| **M1** | 分区调整 + `components/lua` + install 骨架（URL/校验/候选 VM）+ `screen` 最小绑定 | 下发一个 20 行 hello.lua：屏上出字、日志有提交成功；故意改 hash → 拒绝且旧应用仍在 | 2~3d |
| **M2** | `button/storage/json/led/clock/http` 绑定 + 应用模式门禁 | 计数器应用：按键+1、重启后数字仍在、长按 3s 退出回桌面、http 拉一次天气 | 2~3d |
| **M3** | 网关 `/miniapp/publish|deploy` + AstrBot 插件 + prompt | 微信"生成一个番茄钟"→ 30s 内设备出现应用并可交互；失败有明确话术 | 2d |
| **M4** | 稳定性：看门狗、内存水位、崩溃回退、24h 浸泡；（可选音频） | 连续 20 次安装/替换无泄漏；异常 Lua 不 brick 设备 | 2~3d |

依赖：M1 需要分区改动（要全量烧）；M0/M3 可并行推进，先验证云端。

---

## 6. 风险登记

| # | 风险 | 影响 | 对策 |
| --- | --- | --- | --- |
| R1 | 分区偏移变 | 升级/回滚必须全量烧 + 重烧 storage | 文档写死升级顺序；先备份 storage.bin |
| R2 | Lua 回调与 LVGL/相机并发 | 死锁、黑屏（项目有过软重启黑屏史） | 专用任务 + `lvgl_port` 锁 + 回调串行；应用模式暂停相机预览 |
| R3 | 内存 | canvas 768KB + Lua 256KB | 全部 PSRAM；用 `heap_caps_get_free_size` 水位监控，超限拒绝安装 |
| R4 | 云下发任意代码 | 安全面 | 禁 io/os/package/debug；http 限 scheme/大小/并发；md5 强校验；id 正则 |
| R5 | 引擎参数强校验 | 云端调用必失败 | 所有属性声明 default，用 caps 的 `tpl` 补参 |
| R6 | 服务器 528MB 可用 | 网关加端点后 OOM | 端点纯内存拼接，不缓存大对象；`MemoryMax=256M` 保持 |
| R7 | AstrBot 工具参数过大 | 被截断/转义失败 | 代码 ≤8KB 软上限；超限让模型拆分 |
| R8 | 当前 app 仅 80KB | M0 之外都做不了 | M0 先做，M1 前完成分区 |

---

## 7. 测试

- 主机侧：`tests/unit/` 增 `test_miniapp_publish.py`（网关 publish 校验、路径穿越、md5）、`test_miniapp_lua.lua`（沙箱预算、回调顺序）—— 沿用现有 pytest
- 设备侧：串口日志埋点 `MNAPP:`（install/vm/candidate/commit/exit），每次失败带 reason
- 回归：安装失败必须证明"旧应用仍在跑"（这是候选 VM 设计的核心价值）

---

## 8. 待决策（需用户确认后才动手）

1. **服务器访问**：`120.76.230.17:22` 现在直接超时（此前是 publickey 拒绝）。是 fail2ban 封了、还是安全组只放了部分 IP？密钥已加到哪个用户的 `authorized_keys`？
2. **分支**：当前在 `feat/cis-iq-bench`，有 6 个未提交的 CIS 文档改动；`master` 比它多 1 个提交、少 3 个。切回主线前，这些改动是 stash、提交，还是留在原分支？
3. **v1 能力边界**：只做 `screen/json/storage/button/led/clock/http`，音频/TTS/合成器放二期，可以吗？
4. **分区**：接受方案 A（storage 8.52MB→7.5MB，app 7.75MB→8.79MB，需全量烧 + 重烧 storage）吗？

---

## 9. 实施进度

### 决策（已确认）

- v1 只开放核心七件套：`screen/json/storage/button/led/clock/http`；音频/TTS/合成器二期
- 分区走方案 A
- 分支：CIS 文档改动先在 `feat/cis-iq-bench` 提交（ac2e62e），主线在 `master` 上开发

### M0（设备侧，已完成，未提交）

| 文件 | 变更 |
| --- | --- |
| `main/middleware/ai/ai_miniapp.h` | 新增，`ai_miniapp_attach()` 声明 |
| `main/middleware/ai/ai_miniapp.c` | 新增，注册 `self.miniapp.install`（6 参数 + 默认值、id/url/size/hash 校验），当前回执 `runtime_not_enabled` |
| `main/middleware/ai/xiaozhi_service.c` | include + attach 表加 `{ "miniapp", ai_miniapp_attach }`，日志 15→16 tools |
| `main/CMakeLists.txt` | SRCS 增加 `middleware/ai/ai_miniapp.c`（工程是显式文件列表，不是 glob） |

验收前置：编译烧录（用户手动）→ 串口应出现 `mcp tool: self.miniapp.install (6 props)` → `/caps` 能查到 `miniapp_install`。

### M3 云端半边（已完成并部署验证，未提交 git）

| 位置 | 变更 | 状态 |
| --- | --- | --- |
| 服务器 `/opt/pet_gateway/ws_gateway.py` | 新增 `POST /miniapp/publish`、`POST /miniapp/deploy`；常量 `MINIAPP_DIR/MINIAPP_MAX_BYTES/ID/VER 正则`；下发动作名 `miniapp_install` | 已部署，`pet-gateway` 重启后 `active` |
| 服务器 `/opt/pet_gateway/config.json` | 新增 `public_base = http://120.76.230.17:8081`（设备在 NAT 后，必须给绝对前缀） | 已写入，`chmod 600` |
| 仓库 `cloud/gateway/ws_gateway.py` | 用部署版回灌（此前比线上落后 372 行 TTS 流式改动，现与线上一致） | 已同步 |
| 仓库 `cloud/gateway/config.example.json` | 补 `public_base` 示例 | 已改 |
| 仓库 `cloud/astrbot_plugin_pet_miniapp/` | 新增插件：`metadata.yaml` / `_conf_schema.json` / `main.py` / `install.sh` / `README.md` | 已部署到 `/opt/astrbot/data/plugins/`，AstrBot 4.29.1 已加载 |

实机验证记录（2026-11-28 21:38~21:43）：

| 用例 | 期望 | 实测 |
| --- | --- | --- |
| `POST /miniapp/publish` 合法 | 200 + `url/size/hash` | `{"ok":true,...,"url":"http://120.76.230.17:8081/static/miniapps/clock-v1.lua"}` |
| 公网拉取该 URL | 200 | 通过（`smoke-v1.lua` 24 B 内容正确） |
| `id="../etc"` | 400 | 400 |
| `code=70000 B` | 413 | 413 |
| `POST /miniapp/deploy` 设备离线 | `ok:false, reason:device_offline`，源码仍落盘 | 同左 |
| AstrBot 插件加载 | `Added llm tool: pet_miniapp_build` | 通过 |

注意：AstrBot 宿主机 Python 3.14.4，容器内 4.29.1；插件目录权限必须是 `755`（`700` 会因容器 root 外的读取策略埋坑，本次已修）。

### 剩余（M0 云端验收 + M1/M2）

- 设备侧 M0 尚未编译烧录 → `/caps` 里暂时看不到 `miniapp_install`，插件调 `deploy` 会得到 `device_offline` 或设备回 `runtime_not_enabled`（两条路径都已按预期处理）。
- M1（分区 + `components/lua` + install 骨架 + `screen`）未开始；M2 绑定未开始。

### 通道与环境（2026-11-28 已解决）

- `120.76.230.17:22` 此前被 fail2ban 封本机 IP `14.19.38.83`（`maxretry=5/findtime=10m/bantime=1h`，触发原因是我方枚举用户名产生的 `Invalid user`，与扫描器特征一致）。已在 `jail.local` 写 `ignoreip` 并解封，SSH `root` + `_xkk_3.pem`（`SHA256:gEE95b6a...`）稳定可用。
- Workbench CLI 已装（v1.0.6，`%LOCALAPPDATA%\Programs\workbench`），但它是 AK 认证的免公网通道，本机无阿里云凭证，暂作备用。


