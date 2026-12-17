# S13 Lua 小应用子系统 — 实现说明（当前版）

> 状态：**已落地并在真机跑通**（2026-11-29）。本文讲“设备上到底怎么实现的、为什么这么写、坑在哪”，
> 面向改固件的人和排查问题的人。
> 给“写应用的人/云端 LLM”看的是 `S12_小应用Lua_API与生成规范.md` 与 `cloud/skills/pet-miniapp-lua/SKILL.md`；
> 当时的可行性调研见 `S12_小应用Lua运行时_可行性计划.md`（保留历史，不要按旧行号施工）。

---

## 1. 一句话概览

设备里跑一个 **Lua 5.4.4 沙箱**：用户说一句话 → 云端 LLM 生成单文件 Lua → 网关落盘并下发
→ 设备下载、校验 MD5、写入 littlefs、**候选 VM 编译试跑 + 首帧屏障**、原子切换 → 全屏画布上跑
→ 触摸/按键/音效都走宿主页桥接。退出后小应用留在 APPS 列表里，可离线再启动。

```
                      ┌────────────── 云端 ──────────────┐
用户一句话 ── AstrBot 插件 pet_miniapp_build ── POST /miniapp/deploy ── 网关落盘
                      └───────────────┬──────────────────┘
                                      │ WebSocket action: miniapp_install
                                      ▼
设备 ai_miniapp.c ── HTTP GET 源码 ── 校验 size+MD5 ── miniapp_runtime_install()
                                      │
                              s_req_q(深度1) ── miniapp_task（唯一摸 Lua 的任务）
                                      │
                        mi_store_save() → 候选 lua_State → on_start + 首帧 on_tick
                                      │ 失败：旧 VM / 旧源码原样保留
                                      ▼
                              原子切换 s_L，压 Page_Miniapp
                                      │
                    page_miniapp（LVGL 线程）：DRAW_MAIN 画场景 + 26ms 上屏 + 触摸轮询
                                      │
                              screen / input / touch / sound / app.exit
```

## 2. 代码地图

| 文件 | 职责 |
|---|---|
| `main/middleware/miniapp/miniapp_runtime.c/.h` | 唯一的 Lua 任务、安装/启动/切换、输入与触摸环形缓冲、音效任务、VM 内存分配器 |
| `main/middleware/miniapp/miniapp_screen.c/.h` | 双场景（pending/visible/draw）、图元与文本表、脏区 diff |
| `main/middleware/miniapp/miniapp_store.c/.h` | littlefs 仓库：扫描/读取/原子写/删除/SD 导入/SD 自动镜像与开机补装，兼容 M1 平铺布局 |
| `main/middleware/miniapp/miniapp_builtin.c/.h` | 内置示例（snake/g2048/breakout/probe）开机异步装进仓库 |
| `main/middleware/ai/ai_miniapp.c` | MCP 工具 `self.miniapp.install` 的薄封装 |
| `main/ui/page_miniapp.c/.h` | 宿主页面：创建画布、触摸轮询、按键接管、退出 |
| `main/ui/tab_apps.c/.h` | APPS 列表：选中/再点打开/删除 |
| `main/middleware/net/web_server.c` | 调试端点：list / launch / remove / key / touch / sound / install |
| `cloud/gateway/ws_gateway.py` | `POST /miniapp/deploy`、静态发布、action 下发、`/caps` |
| `cloud/astrbot_plugin_pet_miniapp/main.py` | LLM 工具描述、`LUA_SDK` 速查表、调用网关 |
| `cloud/skills/pet-miniapp-lua/SKILL.md` | 给云端 LLM 的精简生成规范 |
| `main/miniapps/*.lua` | 内置示例源码（CMake `EMBED_TXTFILES` 打进固件） |
| `docs/examples/miniapps/tap_target.lua` | 符合规范的参考游戏（打点） |

## 3. 运行时（`miniapp_runtime.c`）

### 3.1 任务与内存（这一版最重要的修复）

- `miniapp_task`：唯一碰 `lua_State` 的任务，**8KB 栈，必须内部 RAM**。
  任务里会 `fopen/fwrite` 落盘 littlefs（SPI flash 操作会关 cache），栈落在 PSRAM 会命中
  `esp_task_stack_is_sane_cache_disabled()` 断言。
- **任务在 `app_main` 末尾（`Page_Main` 装好之后）提前创建**（`miniapp_runtime_start()`）。
  实测：那时 internal free≈23KB / largest≈19KB；等用户点开 APPS 再建，AFE/WiFi/TLS 已把内部堆
  切碎，8KB 连续块拿不到 → `task create failed (8192 B internal)`，之后所有 launch 恒 `runtime_busy`。
- 预占后稳态：internal free≈6.6KB、largest≈5.4KB（见 `/api/system/status` 的 `heap_int_largest`）。
- 创建失败时会 `vQueueDelete(s_req_q)` / `vSemaphoreDelete(s_done)` 把队列收掉再返回失败，
  **不允许留一个永远“满”的队列**（否则后续 launch 全部 busy，只能重启）。
- `s_req_q` 深度 1，`mi_req_t` 用静态缓冲（`s_install_req` / `s_launch_req`），不占调用方栈。

### 3.2 VM 生命周期

1. `miniapp_runtime_install()`（MCP/云端路径）：入队 → 运行时任务里下载（`esp_http_client`）、
   校验 `size` 与 MD5 → `mi_store_save()`（原子写）→ 编译候选 `lua_State`。
2. `miniapp_runtime_launch(_async)()`（APPS/本地路径）：直接从 `mi_store` 读源码，不联网。
3. 候选 VM 通过后：跑全局 `on_start()`，再跑**一次** `on_tick(20)`；
   若 `screen.present()` 返回 true（`s_present_cnt>0`）才算通过，否则回 `no_frame` 并 `lua_close`，
   **旧的 VM 与旧源码不动**。
4. 通过后加锁原子换 `s_L`，`s_cur_id/ver/name` 更新，旧的 `lua_close`。
5. 页面销毁 → `miniapp_runtime_page_closed()` 置 `s_stop_req`，运行时任务下一轮回收 VM。

### 3.3 内存与限制常量

| 常量 | 值 | 说明 |
|---|---|---|
| `MI_TICK_MS` | 20 | 每 tick 传给 `on_tick(dt)` 的 dt |
| `MI_TASK_STACK` | 8KB | 内部 RAM（原因见上） |
| `MI_LUA_BUDGET` | 256KB | Lua 全部堆（PSRAM，自定义 `lua_alloc`） |
| `MI_MAX_SRC` | 64KB | 单应用源码硬上限（生成建议 ≤8KB） |
| `MI_INPUT_RING` | 16 | 按键环形缓冲 |
| `MI_TOUCH_RING` | 32 | 触点环形缓冲 |
| `MI_SCR_MAX_SHAPES` | 128 | 单帧图元上限 |
| `MI_SCR_MAX_TEXTS` | 40 | 单帧文本上限 |
| `MI_SCR_TEXT_MAX` | 127B | 单条文本字节上限 |

Lua 库只开 `base/table/string/math/utf8`，`io/os/package/debug/coroutine/require` 全部置 nil。

### 3.4 输入与触摸通道

- 按键：`iot_button` 回调 → `miniapp_input_push(id|evt<<8)` 环形缓冲；`input.pop()` 取。
  `evt`：0 按下 / 1 抬起 / 2 单击 / 3 双击 / 4 长按结束。
- 触摸：**不靠 LVGL 对象事件**（裸画布上命中/分发不稳，用户实测“点没反应”），
  而是 `page_miniapp` 的 26ms 定时器直接读 `disp_input_dev()` 的按下状态与坐标，
  边沿判 DOWN/MOVE/UP；位移 <3px 的抖动不推 MOVE。
- 抬手用**抬手瞬间的真实坐标**，不能用上次 MOVE 的坐标（否则滑动会退化成 `dx=0` 的假点击）。

## 4. 屏幕（`miniapp_screen.c`）

- 三份场景：`s_pend`（Lua 正在写）、`s_vis`（已提交、正在画）、`s_draw`（LVGL 绘制中），
  全部在 PSRAM（每份 ≈ 图元表 + 文本表）。
- `screen.begin()` 清空 pending，背景置黑；`screen.rect/circle/line/arc/text` 追加到 pending；
  `screen.present()` 做 **diff**：首帧/背景色变化 → `full`；否则逐图元/文本比较，
  把变化区域**累计**成脏矩形（不能覆盖：上一帧还在飞时的脏区要并集，否则球会拖影）。
- 宿主页 `page_miniapp` 每 26ms（≈38fps 上限）调 `miniapp_screen_take_dirty()`
  → `lv_obj_invalidate/_area(s_surface)`，实际绘制在 `DRAW_MAIN` 里 `miniapp_screen_render(layer)`。
- 文本字号：ASCII `size<20→14px`、`20..39→20px`、`≥40→48px`；含中文统一走 CJK bin 字体 28px。
- 一帧超 128 图元 / 40 文本的调用直接丢（不报错）。

**性能事实**：每帧铺全屏背景 = 整屏脏 = 全屏重绘，800×480 大约 21–30fps；
只画变化元素时游戏能到 25–30fps（`tap_target` 实测 29fps / 6ms 渲染）。

## 5. 音效（`miniapp_runtime.c` 的 `sound_task`）

- 专用任务：**prio 1 / core 1 / 3072B 内部栈**。早期 prio 4 与 LVGL 同级、同核，
  导致 `taskLVGL` 被饿死（`UI_PET: lvgl lag 183ms` + `task_wdt: IDLE0`）——这是“音频让触屏卡”的根因。
- 队列深度 8，合并 + 50ms 限流（`s_snd_last_us`），`ms` 上限 120。
- **空闲 3 秒自删**（`vTaskDelete(NULL)`），把 3KB 内部 RAM 还给应用/网络；下次 `sound.beep` 再建。
- 写入走 `audio_service_ext_write_mono_duplex()`：
  - 正在播 TTS/音乐（`audio_service_ext_output_active()` 80ms 活跃窗）→ 直接丢；
  - `xSemaphoreTake(audio_mux, 5ms)` 抢不到就返回、不阻塞。
- 计数 `snd:[ok,fail]` 在 `/api/miniapp/list` 里可查；`/api/miniapp/sound?f=&ms=` 可自检。

## 6. 宿主页（`page_miniapp.c`）

进入：
- 建全屏 root + 子 surface（`DRAW_MAIN` 只挂在子对象上）；
- `pet_overlay_hide()` + `suspend`、`page_main_suspend(true)`；
- 若相机预览在跑则停掉（视频与 WiFi 抢内部 DMA，会把 WS 踢下线）；
- 按键接管：`button_service_set_evt_cb(key_cb)`、`button_service_set_set_long_cb(on_long_exit)`；
  `miniapp_runtime_set_exit_cb(on_app_exit)`；关掉屏保长按，避免和小应用退出冲突。

退出（MODE / `app.exit()` / SET 长按 3s 兜底）：
- 删 timer/对象，恢复浮窗与主页面轮询，恢复屏保长按与浮窗按键通道；
- `miniapp_runtime_page_closed()` 通知运行时回收 VM。

**VOL± 不接管**：始终由 `button_service` 全局调音量（单击 ±10、双击 ±20），应用内也能调；
`input.pop()` 仍会收到按键事件，但应用不该依赖。

## 7. APPS 页（`tab_apps.c`）

- 列表只显示应用名（运行中用绿色字，不加后缀）；不显示 id/版本/大小，不显示“N 个应用”状态文字。
- 交互：第一次点行 = 选中（只改边框，**不重建列表**，所以不会闪回顶部）；已选中的行再点 = 直接打开。
- 删除：右上角固定按钮，3 秒内连点两次确认；正在运行的应用不允许删。
- `reload_store()` 只在 tab 活跃/内容签名变化时重扫；列表变化后 `s_sel = -1`（不默认选中第一行）。

## 8. 安装链路

### 8.1 内置示例
`app_main` 早期调用 `miniapp_builtin_sync_async()`：一次性任务（6KB 内部栈）把
`snake/g2048/breakout/probe` 写进 `/littlefs/apps_rom/<id>/{launcher.json,scripts/main.lua}`（内置只读根）。
尺寸一致就跳过；不一致（例如早期多写了 `\0`）自动重装。源码去 BOM、去尾部 `\0/\r/\n`。

### 8.2 本地自检端点（这是验云端的捷径）
```http
POST /api/miniapp/install?id=tap_target&name=TAP&version=v3
Content-Type: text/plain
<Lua 源码原文>
→ {"ok":1,"launched":1}
```
落盘后异步 launch；`launched:0` 表示落盘成功但运行时没起来（看串口 `MINIAPP_RT`）。

### 8.3 云端
`POST /miniapp/deploy` body：`{"session_id","id","version","name","code","timeout"}`：
网关把 code 发布成 `http://<gateway>/static/miniapps/<id>-<ver>.lua`，算 size+MD5，
再通过 WS 发 `miniapp_install` action；设备 `ai_miniapp.c` 下载校验后回调运行时。
真机验证（2026-11-29）：`cloud_whack`（1874B）部署成功并自动启动，触摸可得分。

### 8.4 SD 自动镜像 + 开机补装（2026-11-30）

背景：`idf.py flash` 默认不动 storage，但补烧 `storage-flash` 会用 `build/storage.bin`
整段覆盖 littlefs，运行时安装的云端小应用会全部丢失。因此仓库层加了两道保护：

- `mi_store_save()` 成功落盘 littlefs 后，原子镜像一份到
  `/sdcard/miniapps/backup/<id>.lua`（先写 `.tmp` 再 `rename`）；SD 未挂载时静默跳过。
- `miniapp_builtin_sync_async()` 的启动任务在装完内置应用后等 3 s（等 SD 挂载），
  调 `mi_store_restore_from_sd()` 扫描备份目录，**只补 littlefs 缺失的 id**，
  已存在的版本不覆盖。
- `mi_store_remove()` 同步删除 SD 镜像，否则删掉的应用下次开机会被 restore 复活。

真机验证（2026-11-30）：
1. 装 `sdtest` → 删 littlefs → 重启 → `/api/miniapp/list` 出现 `sdtest`，版本 `sd-backup`；
2. `POST /api/miniapp/remove?id=sdtest` → 再重启 → 列表保持 4 个，确认 SD 镜像也被删。

2026-11-30 历史应用恢复：从服务器 `/opt/pet_gateway/static/miniapps` 拉回
`cloud_whack-1`、`cloud_catch-1`、`counter-v1`、`demo_clock-1`、`test_pipe-v1` 五个源码，
前四个按原 id/版本重新 `deploy` 并运行验证，源码存 `recovered_miniapps/`。
`test_pipe` 是部署自检，只保留源码未装回。

## 9. 调试端点速查

| 端点 | 用途 |
|---|---|
| `GET /api/miniapp/list` | 已装应用、`current`、`keys/touch` 计数、`snd:[ok,fail]` |
| `POST /api/miniapp/launch?id=` | 启动已装应用（异步） |
| `POST /api/miniapp/install?id=&name=&version=` | body=Lua 源码，落盘并启动 |
| `POST /api/miniapp/remove?id=` | 删除 |
| `GET /api/miniapp/key?k=0..3&e=0..4` | 注入按键（0 SET / 1 MODE / 2 VOL- / 3 VOL+） |
| `GET /api/miniapp/touch?x=&y=&e=0..2` | 注入触点 |
| `GET /api/miniapp/sound?f=&ms=` | 放一声自检 |
| `GET /api/display/shot` | BMP 截图（PIL 可直读） |
| `GET /api/system/status` | `heap_internal` / `heap_int_largest` / link / session |

## 10. 已知问题与判断口径

1. **`net_time` 在 core1 做 TLS 会饿死 IDLE1**，串口周期打
   `task_wdt: IDLE1 ... CPU 1: net_time`。不重启、不影响 UI；要安静可关
   `CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1`（代价是 core1 卡死不再报警）。
2. **首帧语义严格**：`on_tick` 第一次必须 `present()`，否则 `no_frame`。
   生成模板里刷新累加器初值给 `1000`，`reset()` 里也别改回 0（踩过）。
3. **钩子必须全局**：`local function on_tick` 运行时看不见，等于没定义。
4. **运行中不能删应用**：`del_cb` 里会拒绝并直接返回（没有提示弹窗，按钮会继续是“删除”）。
5. 全屏背景每帧重画 = 全屏脏，帧率只有 21–30fps；应用应只画变化元素。

## 11. 可拓展能力（尚未实现，按价值排序）

1. `storage.get/set`（每 app 4KB，最高分/关卡/设置）——可玩性收益最大。
2. `clock.now()`（复用 `net_time_service`）。
3. `screen.textw(text,size)`（文本像素宽，做居中/右对齐）。
4. `touch.swipe()`（引擎侧统一手势判定）。
5. `sound.melody/stop`（多音符与立即停止）。
6. `led.set/breath`（需与同步呼吸灯仲裁）。
7. `app.brightness`（背光 0–100）。
8. `screen.image(path,...)`（贴图，解码+缓存成本高，二期）。
9. `log.print`（生成期调试）。
10. `app.params`（同一份代码复用到不同主题/题目）。

不建议开放：`net.http`、`io`、任意 `require`。

## 12. 本轮源码整理记录（2026-11-29）

- `tab_apps.c`：删掉隐藏的 `s_dot` / `s_state` 死对象与每秒刷新；删掉行内 id/版本/大小与
  `[运行中]` 后缀；头注释按现布局/交互重写；列表变化不再默认选中第一行。
- `page_miniapp.c`：删掉早已不生效的 `s_inflight / s_inflight_tick / s_pend_valid /
  s_pend_area / s_pend_full` 与 `DRAW_POST` 回调、`MI_INFLIGHT_MAX`；修正“VOL± 当方向键”的旧注释；
  退出日志改为涵盖 MODE / `app.exit()` / SET 长按。
- `button_service.c/.h`：删除 `button_service_set_volume_keys_enabled()` 与其标志位
  （VOL± 现在永远是系统音量，接口已无调用方）。
- `miniapp_runtime.h`：栈说明从“16KB PSRAM”改成“8KB 内部 RAM + 开机提前创建”的真实原因。
- 文档：本文新增；`S12_小应用Lua_API与生成规范.md` 修正模板首帧与云入口；可行性计划加“已落地”抬头；
  `S11` 评估加时效性说明。
- 清理后增量构建通过（`display_audio_photo.bin` 0x7d54f0，app 分区余 6%），代码与本文已入本地
  git（`514f30d`）；`docs/求职`、`docs/汇报`、`docs/CIS评估台` 属于个人资料，未纳入该次提交。

## 13. 验收清单（改完必须走的真机步骤）

1. `GET /api/system/status`：`heap_internal` > 5KB；`link.connected` 视环境。
2. `POST /api/miniapp/launch?id=tap_target` → `{"ok":1,"launching":1}`，`list.current=="tap_target"`。
3. 截图确认画面出现（不是全黑），且每秒帧率/CPU 在页脚正常。
4. `touch?x=&y=&e=0` 后 `list.touch` 递增，游戏分数变化。
5. `key?k=1&e=0`（MODE）能退出回 APPS；`k=0` 暂停/继续；VOL± 改系统音量。
6. 云端：`/caps` 有当前 session → `POST /apps/deploy`（v2 目录包）新 id → 设备回 `miniapp_apps_install` 成功、`list` 里出现并 `current` 切换；APPS 列表无需切 tab 自动出现并带云端封面。

## 14. 云端生成闭环收尾记录（2026-12-17）

> 目标：一句话让云端编写 Lua 小应用 → 网关按 ESP-Claw 官方 App 包发布 → 设备下载安装并可直接游玩；
> 同时云端自动生成应用封面。

### 14.1 本轮修掉的阻断

| # | 现象 | 根因 | 修复落点 |
|---|---|---|---|
| 1 | AstrBot 生成后 60 s 超时，设备无反应 | 网关 `/apps/deploy` 下发动作名写成 `apps_install`，固件注册的是 `miniapp_apps_install`（`self.miniapp.apps_install`） | `cloud/gateway/ws_gateway.py`：改动作名；缺 `miniapp_apps_install` caps 返回 `device_no_app_package`；`/health` 增加 `apps_v2_action` |
| 2 | 复杂 Lua（接糖果）解析即重启（Stack protection fault） | `MI_TASK_STACK` 仍为 8 KB，与静态池 `TASK_INT_STATIC(s_mi, 12*1024)` 不一致，Lua parser `luaH_newkey` 栈溢出 | `main/middleware/miniapp/miniapp_runtime.c`：宏改为 `12 * 1024`，与静态栈/报表一致 |
| 3 | 游戏运行几帧后冻结、首帧残留 | 生成代码给 `screen.circle` 等传浮点坐标，`luaL_checkinteger` 报 `number has no integer representation`；连续 3 次 tick 报错触发 `vm_teardown_locked()` | 同文件：新增 `arg_int/arg_optint` 四舍五入容错并用于 `screen.*` 绑定；插件 `LUA_SDK` 提示整数坐标 |
| 4 | 新应用装完不在 APPS 列表，需切 tab 才出现 | APPS 页的 `tick_cb` 轮询 `mi_store_change_seq()`，但包提交路径从未调用 `mi_store_notify_changed()` | `main/middleware/miniapp/miniapp_store.c`：`commit_root()` 成功后 bump 序号 |
| 5 | 封面在 APPS 列表只显示 `LUA` 占位 | 云端先生成 128×128，超出固件 `miniapp_icon.c` 解码缓冲上限 `64×64×8`，被静默放弃；改为 64×64 后正常解码显示 | `cloud/astrbot_plugin_pet_miniapp/main.py`：128 超采样绘制后 LANCZOS 缩 64×64 JPEG；网关自动写 `launcher.json.icon` |

### 14.2 云端插件收尾整理

- `astrbot_plugin_pet_miniapp/main.py`：模块文档串更新为 v2 链路（`/apps/deploy` →
  `miniapp_apps_install`）；`_precheck_code()` 前置静态检查（全局 `on_tick`、禁 `require`、
  禁 `io/os/debug/package/coroutine`、需 `begin/present`）；`REASON_MAP` 补全 v2 回执；
  `_make_cover()` 自动生成 64×64 封面并支持可选 `cover` 参数；
  状态指令同时展示 `miniapp_apps_install`（v2）与 `miniapp_install`（单文件）。
- `_conf_schema.json` 补 `use_app_package` 开关（默认 true，可回退旧接口），`metadata.yaml` 同步 v2 描述。
- 补本地缺失的 `cloud/astrbot_plugin_pet_device/`（与服务器插件同源），补齐 README/install.sh。
- 清理 `cloud/gateway/create_gateway_key.sh` 中硬编码的面板密码（改为环境变量/交互输入），
  `config.example.json` 的公网地址改为 `<server>` 占位符。

### 14.3 真机端到端验证（PC 10.148.98.238 → 设备 10.148.98.252）

| 应用 | 生成结果 | 页面/交互 | 退出与列表 |
|---|---|---|---|
| 打地鼠 `whackamole` | AstrBot 一句话生成，`ok:true, cover=assets/icon.jpg`，包 7,689 B | 9 洞 + 倒计时，触摸计分正常 | MODE 退出回 APPS |
| 石头剪刀布 `rps` | 一句话生成，`cover=assets/icon.jpg` | 三按钮 + 电脑选择 + 输赢提示 | 退出后 APPS 显示紫色“石”字封面 |
| 猜数字 `guessnum` | 一句话生成，`cover=assets/icon.jpg` | 1~9 九宫格按钮 | MODE 退出后 **不切 tab** 自动出现，显示橙黄“猜”字封面 |

> 旧版生成的 `timer` / `catchcandy` / `whackamole` 包不含封面，重新生成或重新发布会自动带封面。
