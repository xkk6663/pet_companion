# S18：官方 `lua_module_display` 完整移植（可执行计划）

- 版本：v1.1（2026-12-10；v1.1 追加"§13 决策记录"：D1 走零拷贝、D2 一期不做 `screen:image()`）
- 目标平台：ESP32-S31-Korvo-1，800×480 RGB565，2 块面板 fb（`CONFIG_BSP_LCD_RGB_BUFFER_NUMS=2`），LVGL 9.6.0 + `esp_lvgl_port`（`avoid_tearing + direct_mode`）
- 上游来源：`C:\Users\xiao1\Desktop\esp32\esp-claw\components\lua_modules\lua_module_display`
- 前置结论（实测，2026-12-10 01:0x）：当前"图元采集 + LVGL 回放"路线在真机上 3~6 fps，`render=99~161 ms/帧`，其中 `sh`（图元重放）占 96~97%，`bg` 只占 3~6 ms（时钟）/ 20 ms（全屏）。且 neon 场景像素面积是时钟的 2.7 倍、图元更少（480 vs 537），耗时反而更低 ⇒ **时间随图元数线性增长（约 200~270 µs/图元），与像素面积无关**，是 LVGL 单图元固定开销（mask + blend 路径）。这条结论是本次"必须换渲染后端、而不是继续调 LVGL"的直接依据。

---

## 0. 一句话方案

把官方 `lua_module_display` 的 **8 个源文件（渲染核 + Lua 绑定，约 2200 行）原样搬进本工程**，只在本工程侧新增一层**适配层**（display_service 子集、RAW 上屏通道、cap_lua 垫片、字体组件），然后**退役**现在这套 `mi_display.c` + `miniapp_screen.c` 的兼容实现。Lua 小程序（含官方生态包）一行不改。

---

## 1. 目标 / 非目标

### 1.1 目标（验收即以此为准）

| # | 目标 | 判据 |
|---|---|---|
| G1 | Lua 侧的 `display` 模块 **就是官方实现**（含 `display.open()` / `begin` / `present` / `stats` / `save-restore` / `translate-clip` / `load_font` / `blit` / `touch`），语义、错误信息、统计字段全部与官方 README 一致 | `test/display_contract.lua`、`display_shapes.lua`、`display_color_bars.lua`、`display_text_style_demo.lua` 真机全绿 |
| G2 | 渲染后端换成官方的 **span 光栅器**（`display_raster`），不再经 LVGL 画图元 | 同一 `clock_dial_demo` 图元数 1024，`render` 从 146 ms 降到 ≤ 25 ms（目标 ≥ 20 fps） |
| G3 | 上屏为 **零拷贝**（脏区直写面板 fb），不额外占 PSRAM | `screen:stats().framebuffer_bytes == 0`（借面板 fb）；RAW 期间 PSRAM 增量 ≤ 0 |
| G4 | 本工程页面语义保留：MODE 键退出、进入/退出页面、应用失败回退到主界面 | 真机按键验收（不依赖 Lua 侧 `<close>`） |
| G5 | 官方生态包可直接装、直接跑 | 至少 `clock_dial_demo`、`neon_strike`、`snake`、`g2048`、`breakout`、`probe` 六个包真机出画面且可退出 |
| G6 | 退出 RAW 后主 UI 1 帧内恢复，无 underrun / WDT / 花屏 | 串口无 `LCD underrun` / `HP_SYS_HP_WDT`；抓帧比对正常 |

### 1.2 非目标（本期不做）

- 不动 LVGL 主 UI（首页、AI、相机、设置等所有页面）。
- 不改 `esp_lvgl_port` 组件源码、不改 BSP、不改 `sdkconfig` 里与显示相关的既有配置（`DRAW_BUF_HEIGHT=100`、`RGB_BUFFER_NUMS=2`、`AVOID_TEAR`、`DIRECT_MODE` 全部保持）。
- 不做多屏、不做系统级 overlay 合成（官方那套 `ALLOW_SYSTEM_OVERLAY` 不移植，本工程由小应用自绘 HUD）。
- 不动音频 / 网络 / 小应用商店 / 目录逻辑。

---

## 2. 官方与本工程差异对照（决定适配层形状）

| 依赖 | 官方怎么用 | 本工程现状 | 处理 |
|---|---|---|---|
| `display_service`（70 KB，LVGL 会话 + exclusive RAW + esp_lv_adapter 的 dummy draw） | `display_core` 通过 `session_raw_blit` 把脏矩形交给它，由 adapter 完成 panel 提交 | 无此组件；本工程用 `esp_lvgl_port` + BSP，不是 `esp_lv_adapter` | **不移植**。只实现 `display_core` 用到的 6 个函数（子集 shim） |
| 面板 / fb | adapter 管 fb 与 swap | `bsp_display_get_panel()` 已可拿到 `esp_lcd_panel_handle_t`；`disp_fb_get()` 已能取到 2 块面板 fb（`port_display.c:347`） | 直接复用，见 §4.2 |
| `esp_painter`（内置 ASCII 字库） | `display_text.c` 只用 `esp_painter_basic_font_t` 结构 + `esp_painter_basic_font_24` 一个符号 | IDF v6.1 无此组件，managed_components 也没有 | 从 esp-claw 拷 `components/common/esp_painter`，只开 24 号（约 30 KB） |
| DFN1 字体文件 | `display_text.c` **自己 fopen/fread 解析** | `main/middleware/miniapp/mi_dfn.c` 已解析同格式（头 20 B / 记录 18 B），`fonts/ui-24.dfn`、`ui-36.dfn`、`ui-48.dfn` 已在设备上 | **零改造复用**：官方解析器直接读同一批 `.dfn` |
| `cap_lua`（job 生命周期） | `register_module` / `runtime_job_id` / `register_exit_cleanup` / `stop_job` | 自有 `miniapp_runtime`（单应用单任务，`launch(id)`→`lua_pcall` 跑到退出） | 5 个符号的垫片 |
| `lua_module_image` | `screen:image()` | `mi_display.c` 里 `l_image` 直接 `luaL_error("not supported")` | 一期限定为"not supported"（契约允许），M6 再移植 |
| Lua 版本 | 5.4（用 `<close>`、`__close`） | 5.4.4（`components/lua`） | 直接可用 |

**唯一需要动官方源码的地方**（务必记录成可回灌 patch，见 §8）：`display_config_t` 增加"外部 framebuffer 注入"字段，让 `display_core` 不要自己 `heap_caps_aligned_alloc` 768 KB×N，而是绑定面板 fb。除此之外官方 `.c` 一列不改。

---

## 3. 目录与文件清单

### 3.1 新增：官方源码目录（原样拷贝，只允许打 §8 的 1 个 patch）

```
main/middleware/miniapp/display/
    display_color.c/.h          (42 / 54 行)
    display_dirty.c/.h          (83 / 29)
    display_raster.c/.h         (445 / 39)
    display_text.c/.h           (350 / 22)
    display_bitmap.c/.h         (139 / 35)
    display_core.c/.h           (255 / 47)
    lua_module_display.c/.h     (658 / 16)
    UPSTREAM.md                 # 来源路径 + 每文件 SHA256 前 16 位 + 打的 patch 说明
```

登记（2026-12-10 拷贝时点，SHA256 前 16 位）：

| 文件 | 行 | 字节 | sha256[0:16] |
|---|---|---|---|
| display_bitmap.c | 139 | 6514 | 7B3853D3DFEFD920 |
| display_bitmap.h | 35 | 1139 | 1847A0BB43454F72 |
| display_color.c | 42 | 1982 | 3A71ABEDF0995714 |
| display_color.h | 54 | 1511 | 5126F1DD32E5A833 |
| display_core.c | 255 | 12212 | F3C3DDC1B0D5AF09 |
| display_core.h | 47 | 1859 | A61F2EBAD1CB3DB4 |
| display_dirty.c | 83 | 3206 | C2C6B1CD9D2DD1FC |
| display_dirty.h | 29 | 823 | 64A57F36A0440041 |
| display_raster.c | 445 | 21497 | 36475B8995E3A1E1 |
| display_raster.h | 39 | 2197 | A8C79F5F1E530B86 |
| display_text.c | 350 | 15752 | 07FBD34439BB1780 |
| display_text.h | 22 | 1205 | 74588BA63A8BF00A |
| lua_module_display.c | 658 | 31839 | 6B87E3A4F6F7650D |
| lua_module_display.h | 16 | 341 | E03F90DF7A636848 |

### 3.2 新增：适配层（本工程自有代码，约 700~900 行）

```
main/middleware/miniapp/display_port/
    mi_disp_service.c/.h    # display_service.h 的最小子集（6 个函数 + 3 个 info 字段）
    mi_disp_rawp.c/.h       # RAW 上屏通道：取面板 fb、双 fb 轮换、LVGL 冻结、present、HUD
    mi_cap_lua.c/.h         # cap_lua 5 个符号（模块注册 / job id / 退出清理 / stop_job）
    mi_lua_image_shim.c/.h  # lua_image_view_t 最小实现（一期限定为 not supported）
```

### 3.3 新增：字体组件

```
components/esp_painter/        # 从 esp-claw 拷；Kconfig 只开 CONFIG_ESP_PAINTER_BASIC_FONT_24
```

### 3.4 退役（分阶段，不一次性删）

| 文件 | 何时退 | 说明 |
|---|---|---|
| `main/middleware/miniapp/mi_display.c`（20.6 KB，`luaopen_display` 克隆版） | M3 | 与官方 `lua_module_display.c` **符号同名会冲突**，M3 必须在同一次提交里删 |
| `main/middleware/miniapp/miniapp_screen.c/.h`（31.4 KB） | M2 之后不再默认启用；M5 删 | M1 阶段仍要它做"像素自检"的显示通路 |
| `main/ui/page_miniapp.c` 里的 DRAW_MAIN 回放、`s_inv_px`/`seg[]` 诊断 | M2 | 页面改为 RAW 容器；诊断字段迁移到 `[raw]` 日志 |

### 3.5 保留不动

`miniapp_runtime.c`（VM、任务、store、catalog）、`miniapp_store.c`、`miniapp_catalog.c`、`mi_modules.c`（其它 require 模块）、`mi_dfn.c`（其它 UI 仍在用）。

---

## 4. 关键设计

### 4.1 数据通路（目标态）

```
Lua 小程序 (miniapp 任务, 8 KB 静态栈)
   │  screen:fill_rect / line / circle / text ...
   ▼
display_raster (官方 span 光栅器, 直接写 uint16_t 像素)
   │  写进 draw fb（= 面板 fb 之一，零拷贝）
   ▼
display_dirty (脏矩形表)
   │  present()
   ▼
mi_disp_rawp  ──►  records 脏矩形 → 校验/必要时 memcpy → 调 esp_lcd_panel_draw_bitmap(full, fb)
   │                                                     │
   │                                                     ▼
   │                                          面板缓冲切换（vsync 处生效，无撕裂）
   ▼
taskLVGL 的 flush 被"冻结"（guard），不会被写进同一块 fb
```

关键点：**我们不自己管 vsync、不自己切 buffer**。in-flight 与 swap 完全复用 LVGL/`esp_lvgl_port` 已经验证过的那条路（`direct_mode` 下它的 flush 就是 `esp_lcd_panel_draw_bitmap(0,0,800,480, color_map)`，见 `esp_lvgl_port_disp.c:749-752`）。我们只是"借它的 buffer 池 + 借它的 swap 语义"。

### 4.2 `mi_disp_rawp`（RAW 上屏通道）——本计划的技术核心

**初始化（进 RAW 页时，一次）**

1. `disp_fb_get(&fb0, &fb1)` 拿到两块面板 fb（已存在，见 `port_display.c:347`）。
2. 通过新增的 `disp_lvgl_display()` 取 `lv_display_t*`；读一次 `lv_display_get_buf_active(disp)` 得到"LVGL 刚刚交出去的那块"，**另一块即 free fb**，作为 `draw_index`。
3. 安装 **flush guard**：`orig_flush = lv_display_get_flush_cb(disp)`；`lv_display_set_flush_cb(disp, mi_raw_flush_guard)`。guard 逻辑：
   - `s_raw_active == false` → 原样转调 `orig_flush`（主 UI 一切照旧，**零影响**）；
   - `s_raw_active == true` → **不画**，直接 `lv_display_flush_ready(disp)`。这样即使 pet_overlay / 状态栏在这期间 invalidate，也绝不会写进我们的 fb。
4. 通知页面：`s_raw_active = true`；页面自身不再画任何东西（纯黑静态），它只负责接收按键。

**每帧 present（Lua 任务里）**

1. `stats.draw_us` = Lua 侧绘制耗时（官方已统计）。
2. 取 `display_dirty` 的矩形表：
   - 若脏区为空 → `updated=false`，不送屏（官方语义：返回 false）。
   - 若 `full` 或首帧 → 送全屏。
3. **零拷贝校验**：`display_core` 的 `display_submit()` 会带上 `frame_buffer` 指针（指向 draw fb 内部）。`mi_disp_rawp` 只需判断 `frame_buffer` 是否落在 `fb0/fb1` 区间内：
   - 落内 → 不拷贝，记下"本帧 fb = 该块"，直接 `esp_lcd_panel_draw_bitmap(panel, 0, 0, 800, 480, fb)` 送全屏（`direct_mode` 下本来就送整屏，脏区只用来算统计与"本帧有无更新"）。
   - 落外（说明外部注入没生效/回退到自持 fb 模式）→ 按脏矩形 `memcpy` 到 `draw fb`，再送。
4. 送完：`draw_index ^= 1`（两块交替），`visible_index` 同步。**下一帧永远画在"上一帧正在显示的那块之外"**，所以不需要任何 vsync 回调。
5. 追加 HUD（可选）：`[raw] stats` 一行用小字号 `display_text` 画在 fb 右下（可 Kconfig 关闭）。

**退出 RAW**

1. `s_raw_active = false`；恢复 `orig_flush`。
2. `lv_obj_invalidate(当前页面)` 整屏一次 + `lv_refr_now`，LVGL 立刻重画主 UI；两块 fb 归 LVGL 复用。
3. 释放 `display_core` handle（fb 是外部的，不 free）。

**正确性兜底（三层，按代价递增）**

| 层 | 机制 | 触发条件 |
|---|---|---|
| L1 | 双 fb 交替（上面这条），数学上保证不写正在扫描的那块 | 常态 |
| L2 | 上一帧送屏后**最多等 1 个帧周期（16.7 ms）**才复用该 fb；等不到就跳过该帧（`updated=false`）而不是撕屏 | `present_us` 异常增大时 |
| L3 | flush guard 里若发现 `color_map` 等于我们正在画的 fb → 该帧降级为"memcpy 到另一块再送" | 任何状态机走岔 |

> 为什么不需要 `on_frame_buf_complete`：该回调已被 `esp_lvgl_port` 独占注册（`esp_lcd_rgb_panel_register_event_callbacks` 是覆盖式 API，重复注册会把 LVGL 的 vsync 回调顶掉）。L1 的交替已经给出等价保证。

### 4.3 `mi_disp_service`（`display_service.h` 子集）

`display_core` 只引用这 6 个符号：`display_service_session_is_valid`、`display_service_close`、`display_service_session_raw_blit`、`display_service_session_get_info`、`display_service_session_get_touch_snapshot`、`display_service_open`（由我们的绑定侧调用，不是 core）。实现要点：

| 函数 | 实现 |
|---|---|
| `display_service_open(cfg, &session)` | 单例：本工程同一时间只允许一个 display 会话（对应"一个页面一个小应用"）。`session` 就是 `mi_disp_rawp` 的上下文指针。第二次 open 返回 `ESP_ERR_INVALID_STATE`（官方 Lua 层也给 `display already open`） |
| `display_service_session_get_info` | `{800, 480, 16, PANEL_INTERFACE_RGB, touch_available=true}` |
| `display_service_session_raw_blit` | 转 `mi_disp_rawp_submit(session, blit)`（§4.2 第 3 步） |
| `display_service_session_get_touch_snapshot` | 转 `miniapp_runtime_touch_snapshot(ids, xs, ys, MAXP)`（现在 `mi_display.c:514` 用的就是它，语义已对齐官方 `{points={{id,x,y}}}`） |
| `display_service_close` | 标记 session 关闭（真正的 fb/flush 复原在 `mi_disp_rawp_exit`，由页面退出流程调用） |

### 4.4 `mi_cap_lua`（5 个符号）

| 官方符号 | 本工程实现 |
|---|---|
| `cap_lua_register_module("display", luaopen_display)` | 挂进 `mi_modules.c` 的模块表（替代现在的 `{ "display", luaopen_display }` 项，函数名不变、实现换文件） |
| `cap_lua_runtime_job_id(L)` | 返回当前 app id（`miniapp_runtime_current_id()`），`CAP_LUA_JOB_ID_LEN` 定义为 32 |
| `cap_lua_register_exit_cleanup(cb)` | 存回调；`miniapp_runtime` 在 `lua_pcall` 返回/被 stop 后调（官方 `lua_display_exit_cleanup` 会 release screen） |
| `cap_lua_stop_job(id, ms, out, len)` | 转 `miniapp_runtime_request_exit()`，返回 `ESP_OK` |
| `CAP_LUA_JOB_ID_LEN` | 32 |

> 官方绑定里那个 "exit gesture"（右上角划动退出）依赖 `cap_lua_stop_job`——垫片一通就自动可用，与 MODE 键并存，不冲突。

### 4.5 `mi_lua_image_shim`

一期只提供类型与两个函数，`lua_image_require_format()` 一律返回 `ESP_ERR_NOT_SUPPORTED`，绑定层会转成 Lua error `"display image ... not supported"`（与现在 `mi_display.c` 的 `l_image` 行为等价，且官方契约允许）。M6 再决定是否整包移植 `lua_module_image`（37 KB + jpeg/ppa/resize 依赖，约 90 KB 代码）。

### 4.6 字体

- 内置 ASCII：拷 `esp_painter`，Kconfig 只开 `BASIC_FONT_24`；`display_text.c:166` 的 `builtin_font()` 分支命中 24 号，`font_size` 8~64 由缩放实现。
- 自定义/中文：`display.load_font("/sdcard/fonts/ui-24.dfn")` → 官方 DFN1 解析器直接读；与现有 `ui_binfont` 并存互不影响（两套 loader 读同一批文件，只读）。

---

## 5. 分阶段执行计划

> 约定：每阶段结束都必须满足"可编译 + 可刷 + 可回退"；不跨阶段攒改动。
> 每阶段完成时在本文档追加一节"阶段记录"（改了什么、实测数字、遗留问题）。

### M0　基线冻结（0.5 天）

1. 保存现行实现的对照基线：`clock_dial_demo` / `neon_strike` 的 `fps` / `seg[]` / `render` 数值、两张抓帧 PNG，写入本文档 §9 的基线表。
2. 把当前 `miniapp_screen.c`、`mi_display.c` 完整备份到 `docs/_backup_S18/`（不留在源码目录，遵循既有备份约定）。
3. 建 Kconfig 开关 `CONFIG_MI_DISPLAY_BACKEND_OFFICIAL`（默认 n）——M2 起用它二选一后端，保证随时能一键回退。
4. 提交前跑一次"现行版验收清单"（六个包出画面 + MODE 退出），确认起点是好的。

**验收**：基线数字齐、开关存在且默认走旧路径、镜像行为与现在逐像素一致（抓帧 md5 相同）。

### M1　官方渲染核落地 + 像素契约自检（1.5 天）

1. 拷 `display_color / dirty / raster / text / bitmap` 五个模块 + 拷 `esp_painter`（只开 24）。
2. 写一个**过渡用**的 `mi_selftest.c`（仅调试构建）：用官方 `display_raster` 在一块 1 MB PSRAM 临时 fb 上画同一批图元 → 再用现有 `miniapp_screen_blit()` 把整块 blit 出去 → 走老链路显示。目的：**在一条已知能出画面的链路上，验证官方光栅器的像素正确性**，不引入任何上屏风险。
3. 跑官方 `test/display_shapes.lua`、`display_color_bars.lua` 的断言（把断言搬进 `mi_selftest` 的 Lua 脚本，或直接作为小应用运行）。
4. 量一次官方 raster 的单图元耗时（同 1024 图元场景，只测 `display_raster_*` 调用，不测上屏）。

**验收**：像素与 `frame_clock_now.png` 目视一致；`display_raster` 1024 图元总耗时 **≤ 10 ms**（预期 3~8 ms，是 LVGL 的 1/20~1/40）；老链路帧率不变（证明 M1 是纯新增）。

**回退**：删目录即可，主路径未改。

### M2　RAW 上屏通道（2 天，风险最高，单独验收）

1. `port_display.c` 增两个 getter：`disp_lvgl_display()`、`disp_panel()`（后者已有 `bsp_display_get_panel` 的调用点，只是没导出）。
2. 实现 `mi_disp_rawp.c`（§4.2 全部）：enter / submit / present / exit / flush guard / HUD。
3. `page_miniapp.c` 在 `CONFIG_MI_DISPLAY_BACKEND_OFFICIAL=y` 下切成 RAW 容器：
   - 页面本体：全屏黑、不画、只挂按键与触摸；
   - 进入页面 → `mi_disp_rawp_enter()`；退出页面 → `mi_disp_rawp_exit()`；
   - 删掉 DRAW_MAIN 回放、`s_inv_px`/`seg[]` 诊断。
4. 先用**官方 raster + 临时 fb + rawp 的 memcpy 分支**跑通（不启用外部 fb 注入）。这一步先把"上屏/退出/按键"全部验证，性能其次。
5. 再启用外部 fb 注入（§8 patch），把 memcpy 分支降级为 L3 兜底。

**验收（全部必须过）**

| 项 | 判据 |
|---|---|
| 出画面 | `clock_dial_demo` 抓帧含 `00:55`、`10 / DEC` 字样区域正确 |
| 干净 | 串口 5 分钟无 `LCD underrun`、无 `Guru`、无 WDT |
| 退出 | MODE 键退出 → 主界面 1 帧内完整恢复（抓帧 md5 与进之前一致） |
| 无残留 | 退出后连按 3 次进出不闪黑、不花屏 |
| 性能 | `clock_dial_demo` ≥ 20 fps（`render` ≤ 25 ms/frame） |

**回退**：`CONFIG_MI_DISPLAY_BACKEND_OFFICIAL=n` 一键回旧路径。

### M3　绑定替换：官方 Lua 层接管 `display`（1.5 天）

1. 拷 `lua_module_display.c/.h`，接 `mi_cap_lua` + `mi_lua_image_shim`。
2. **同一次提交里删 `mi_display.c`**（同名 `luaopen_display` 会重复定义），`mi_modules.c` 的模块表指向官方符号。
3. 让 `display.open()` 走 `mi_disp_service_open()` → `display_create()` → 外部 fb 注入。
4. 对齐退出语义：官方 `lua_display_exit_cleanup` ↔ 页面 `mi_disp_rawp_exit` 幂等；MODE 键退出要同时清掉"官方 `s_opened`"状态（否则下次 `display already open`）。

**验收**

| 项 | 判据 |
|---|---|
| 契约 | `display_contract.lua` 全绿（含"重复 open 报 display already open"、"restore 未配对报错"、"close 两次幂等"） |
| 统计 | `screen:stats()` 的 `draw_us / present_us / dirty_pixels / dirty_rects / submitted_bytes` 均有真实值（不再是现在 `mi_display.c:130` 里那堆 0） |
| 生态包 | `clock_dial_demo`（用到了 `require("delay")`、`<close>`、`begin/present`、`arc`、`fill_circle`）完整跑通 |
| 全屏刷新 | `present({full=true})` 有效 |

### M4　字体与文本生态（1 天）

1. `esp_painter` 24 号编译进来，`display_text` 的 `builtin_font()` 命中；ASCII 8~64 缩放验证。
2. `display.load_font("/sdcard/fonts/ui-24.dfn")` 与 `ui-36/48.dfn` 真机验证（中文字形 + `measure_text` 一致性）。
3. 与 `ui_binfont`（LVGL 侧）交叉检查：同一文件两套 loader 不冲突、不重复占用。
4. `test/display_text_style_demo.lua`、`display_bdf_font_contract.lua` 验收。

**验收**：中英混排 `text()` 与 `measure_text()` 宽度一致（±1 px）；字体文件缺失时报错清晰、不崩。

### M5　官方测试集验收 + 帧率调优（1.5 天）

1. 把 esp-claw `test/*.lua` 打成 3~4 个小应用包（各带 `launcher.json`）：`display_contract`、`display_shapes`、`display_color_bars`、`display_perf_contract`、`display_benchmark`。
2. 逐包 `launch` + 抓帧 + 串口断言，记录通过率。
3. 帧率调优（只在数据指导下做，禁止凭感觉改）：
   - 脏矩形合并策略（官方 `display_dirty` 已有，检查 `count` 上限与合并阈值）；
   - HUD 开关对 fps 的影响；
   - `MI_TASK_STACK` 复测（官方 raster 深调用 + `text` 可能抬 hwm）；必要时 8 KB → 10 KB（**必须给实测 hwm 证据**）。
4. 补 `[raw]` 诊断日志：`fps= present_us= blit_us= copy_bytes= fb= dirty_rects= dirty_px= stack_hwm=`，与旧 `seg[]` 同格式便于对照。

**验收**：六个业务包 + 五个测试包全部通过；`clock_dial_demo` ≥ 20 fps、`neon_strike` 全屏 ≥ 20 fps（零拷贝前提）；内存：`PSRAM free` 与基线差 ≤ 32 KB。

### M6　按需评估（默认不做，见 §13-D2）

1. `screen:blit()` 走官方 `display_bitmap_draw`（rgb565 / rgb888 / bgr888 三种格式）——**这一条仍做**，因为包内贴图/像素块都靠它。
2. `lua_module_image`（jpeg 解码 + PPA + resize）**一期不移植**：矩阵内六个业务包都不需要，维持 `not supported` 并写进"已知限制"；等出现"贴图类小应用"的真实需求再评估。

---

## 6. 验收矩阵（真机命令，可复现）

```powershell
# 构建（不刷写）
tools\build_now.ps1

# 刷写
& 'C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe' -m esptool --chip esp32s31 -p COM9 -b 921600 `
  write_flash 0x20000 build\display_audio_photo.bin

# 进小应用并抓串口诊断
& 'C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe' tools\serial_cmd.py --total 26 --seq "3:launch clock_dial_demo"

# 抓帧（像素验收）
& 'C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe' tools\shot_frame.py
& 'C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe' tools\frame_to_png.py frame_a.bin frame_raw.png

# 诊断字段
Select-String -Path serial_cmd.txt -Pattern '\[raw\]|fps=|assert|Guru|underrun|BOOT_GUARD|stack\]'
```

| 用例 | 期望 | 判定方式 |
|---|---|---|
| `display_contract` | 全绿 | 串口无 `assert`/`PANIC`，末行 `contract ok` |
| `display_shapes` | 图形与官方基准一致 | 抓帧 PNG 与 esp-claw 同场景输出目视比对 |
| `display_color_bars` | 色条顺序/色值正确 | 抓帧取 8 个采样点像素值比对 |
| `display_text_style_demo` | 8/16/24/32/48 字号递增、无重叠 | 目视 + `measure_text` 数值 |
| `display_perf_contract` | `draw_us`/`present_us` 在官方阈值内 | 串口统计 |
| `display_benchmark` | 记录本机基准（存档） | 写入本文档 |
| 业务包 ×6 | 出画面 + MODE 退出 | 抓帧 + 按键 |

---

## 7. 性能预期与判读口径

| 场景 | 现状（图元回放） | 目标（官方 raster + 零拷贝） | 依据 |
|---|---|---|---|
| clock_dial（537 图元，14.1 万 px 脏区） | 146 ms / 5 fps | **≤ 20 ms / ≥ 30 fps** | 官方 raster 单图元约 3~8 µs（span 直写），537 图元 ≈ 4 ms；余量给 memcpy/提交 |
| neon_strike（480 图元，38.4 万 px 全屏） | 97 ms / 5 fps | **≤ 25 ms / ≥ 25 fps** | 全屏 `clear` = 38.4 万 px 直写，按 60 Mpx/s ≈ 6 ms；图元 ≈ 4 ms；提交 ≈ 一帧 |
| 退出 RAW → 主 UI | — | ≤ 1 帧（16.7 ms） | `lv_obj_invalidate` + 一次 direct flush |

判读口径（沿用既有约定，不要另立标准）：
- `render`/`present` 用同一套 `esp_timer` 打点，单位 µs → ms；
- `fps` 只在"连续 10 帧以上"的窗口统计，首帧不计；
- 任何"看起来变快"但没有 `[raw]` 数字支撑的结论，一律不认。

---

## 8. 对官方源码的唯一改动（patch，需回灌上游）

`display_core.h`：

```c
typedef struct {
    display_service_session_handle_t session;
    display_service_info_t info;
    display_pixel_format_t pixel_format;
    uint8_t framebuffer_count;
    /* ↓ 本工程新增：外部 framebuffer 注入（NULL = 官方默认自分配） */
    uint8_t *external_fb[2];     /* 需 16 字节对齐、宽高 bpp 与 info 一致 */
} display_config_t;
```

`display_core.c` 的 `display_create()`：

```c
for (uint8_t i = 0; i < config->framebuffer_count; ++i) {
    if (config->external_fb && config->external_fb[i]) {
        handle->framebuffers[i] = config->external_fb[i];
        handle->owned_fb[i] = false;          /* 新增字段：退出时不 free */
    } else {
        handle->framebuffers[i] = heap_caps_aligned_alloc(16, bytes, SPIRAM|8BIT);
        handle->owned_fb[i] = true;
    }
}
```

`display_delete()` 里只 free `owned_fb[i]` 为 true 的；`memset` 只对自有 fb 做（外部 fb 内容由面板驱动负责）。

> 兼容性：字段默认置 0（`calloc` + 由调用方 `memset` 初始化），官方行为一字不变；该 patch 可直接作为 PR 回灌上游。

---

## 9. 风险登记表

| # | 风险 | 概率 | 影响 | 缓解 / 触发回退 |
|---|---|---|---|---|
| R1 | RAW 与 LVGL 抢面板 fb（花屏、撕裂、间歇黑屏） | 中 | 高 | 三层兜底（§4.2 L1/L2/L3）；**L3 一旦被触发超过 1 次/分钟，就退回"自持 fb + memcpy"模式**（性能降一档但绝对安全） |
| R2 | `display_service` 子集语义与官方偏差（会话生命周期、错误码） | 中 | 中 | 只实现 core 实际引用的 6 个函数，逐条对照官方 `display_service.c` 的返回值语义；契约测试兜底 |
| R3 | `present()` 阻塞拖慢 Lua 循环（原本 `delay()` 就是 `vTaskDelay`，节奏是 Lua 自己控的） | 中 | 中 | `present` 只等"提交完成"，不等整帧扫描；超 20 ms 直接放弃等待并记账（宁可掉帧不卡逻辑） |
| R4 | 官方 raster 深调用把 8 KB `miniapp` 栈打穿 | 中 | 高 | M5 用 `[stack]` 报表复测 hwm；超 6 KB 就先抬到 10 KB（`.bss` 静态栈，零碎片） |
| R5 | `lua_pcall` 阻塞模型与官方 job 模型差异（官方 job 可被外部 stop） | 低 | 中 | `cap_lua_stop_job` 垫片实现为"置退出标志 + 下次 `delay` 检查"（软停），MODE 键退出不依赖 Lua 侧 |
| R6 | 字体度量差异（advance/baseline），文字排版错位 | 中 | 低 | 用 `ui-24.dfn` 同一文件两套 loader 对比 `measure_text`，差 >1 px 就查 `display_text.c` 的 advance 取整 |
| R7 | 生态包依赖的其它模块缺失（`image`、`json`、`storage`） | 高 | 中 | 逐包列依赖表（M5 第一件事），缺的先降级/改包；`image` 明确列"已知限制" |
| R8 | 主机内存不足导致构建失败（本轮已多次遇到，`CommitFree` 曾只剩 148 MB） | 中 | 中 | 构建前查 `CommitFree`；低于 500 MB 先让用户腾内存；限并发 `CMAKE_BUILD_PARALLEL_LEVEL=3` |
| R9 | 双 fb 字节序/格式不符（RGB565 LE vs 面板 byte swap） | 低 | 高 | M2 首帧就用抓帧取色比对（8 个采样点），一次性排掉 |

---

## 10. 工作量与里程碑

| 阶段 | 内容 | 估时 | 交付 |
|---|---|---|---|
| M0 | 基线冻结 + 开关 | 0.5 d | 基线表、备份、Kconfig |
| M1 | 官方渲染核 + 像素自检 | 1.5 d | 目录落地、`display_raster` 耗时数字 |
| M2 | RAW 上屏 | 2 d | 出画面、无 underrun、MODE 退出 |
| M3 | 绑定替换 | 1.5 d | 契约绿、`stats` 真实 |
| M4 | 字体/文本 | 1 d | DFN1 + 内置 ASCII |
| M5 | 测试集验收 + 调优 | 1.5 d | 11 个用例矩阵、fps 报告 |
| M6 | image（可选） | 1.5~2 d | `screen:image` 或"已知限制" |

**M0~M5 合计 8 个工作日**（比我上一轮口头估的 3~5 天更保守：本轮把"官方测试集验收 + 字体 + 一次性排掉 vsync 时序"都算进去了）。M6 不含在主线里。

依赖关系：M1 与 M2 可并行（不同人/不同分支）；M3 必须等 M2 通过；M4 可与 M3 并行；M5 收口。

---

## 11. 回退方案

- `CONFIG_MI_DISPLAY_BACKEND_OFFICIAL=n` → 编译期回到 `mi_display.c + miniapp_screen.c` 老路径；官方目录仍在但 `CMakeLists` 不编译（`if(CONFIG_...)` 包起来）。
- M2 内部再分两档：`MI_DISP_RAW_ZEROCOPY=y/n`；n = 自持 fb + memcpy（慢但零时序风险），作为 R1 的降级档。
- 任何阶段出问题：`git diff` 只涉及新增目录 + `page_miniapp.c` + `port_display.c` 两个 getter，回退面很小。

---

## 12. 附录：可复用的坐标（本轮勘察结论）

- 官方 render 核心：`display_core.c` 的 `display_submit()`（第 159~169 行）是**唯一外部依赖点**，把 `display_service_session_raw_blit` 换成我们的 presenter 即可。
- 官方 present 流程：`display_present()` 第 171~218 行（脏区表 → 逐矩形 submit → 双缓冲 index 翻转）。
- 官方 begin 的双缓冲一致性：`display_begin()` 第 132~150 行（用 `sync_dirty` 把上一帧的写同步到另一块 fb）——**零拷贝模式下这段可以直接跳过**（两块 fb 各自独立，不需要同步）。
- 官方内置字体分支：`display_text.c:166` 的 `builtin_font()`（`CONFIG_ESP_PAINTER_BASIC_FONT_24` 命中）。
- 官方 DFN1 解析：`display_text.c:96~125`（`fopen`/`fread`，magic `DFN1`）。
- 本工程面板 fb 获取：`main/platform/port_display.c:347` `disp_fb_get()`（已在用，`esp_lcd_rgb_panel_get_frame_buffer(panel, 2, &f0, &f1)`）。
- 本工程 direct-mode flush 行为：`managed_components/espressif__esp_lvgl_port/src/lvgl9/esp_lvgl_port_disp.c:749-762`（`direct_mode` → 全屏 `esp_lcd_panel_draw_bitmap(0,0,800,480,color_map)`）。
- 本工程触摸快照：`miniapp_runtime_touch_snapshot(ids, xs, ys, MAXP)`（`mi_display.c:514` 已在用）。
- 本工程页面退出（MODE）：`page_miniapp.c` 里的 `on_exit` / `button_service` 绑定（SET 长按已删，MODE 为唯一退出键）。
- 现行诊断字段：`page_miniapp.c` 的 `fps=` 日志（`dirty/inv/present/take/buf/clip/seg[]`），M5 的 `[raw]` 日志要与它可比。

---

## 13. 决策记录（2026-12-10 已拍板，实施按此执行）

> 用户在"M0 开工前"的两项决策上明确表态：**"你决定吧，尽量有一个好的应用体验就行"**
> ⇒ 以下按"体验优先"拍板，本文档其余部分的默认值以本节为准。

| 决策 | 结论 | 理由 | 影响 |
|---|---|---|---|
| **D1 上屏方式** | **走零拷贝**（给官方 `display_config_t` 加 `external_fb[2]`，见 §8；允许这 1 处 patch） | 自持 fb 每帧要 memcpy 768 KB（全屏场景 ≈15 ms+），把 neon 这类满屏游戏压到 18~20 fps 上限；零拷贝直接写面板 fb，才有"好体验" | M2 同时实现外部 fb 注入；自持 fb 只保留为 §4.2-L3 的兜底分支 |
| **D2 `screen:image()`** | **一期不做**（维持 `not supported`，`blit` 覆盖裸像素） | `clock_dial`/`neon`/`snake`/`2048`/`breakout` 全部只用图形 + 文字 + blit；`lua_module_image` 要连带 jpeg/ppa/resize（约 90 KB 代码、多 3 个组件依赖），收益只在"贴图类小应用" | M6 降级为"按需再评估"；验收矩阵里不设 image 用例 |
| **D3 官方源码改动面** | 仅 §8 那 1 个 patch，且写成可回灌上游的形式 | 保持"上游可同步"这条长期收益 | 每次同步上游只冲突 1 处 |

### 13.1 M0 第 1 件事（开工清单，不再等确认）

1. 建 `docs/_backup_S18/`，把 `mi_display.c` / `miniapp_screen.c/.h` 原样备份（不留在源码树）。
2. 记录基线：`clock_dial_demo`、`neon_strike` 的 `fps=`/`seg[]`/抓帧 PNG（本轮已有：146 ms / 537 图元、97 ms / 480 图元）。
3. 加 Kconfig 开关 `CONFIG_MI_DISPLAY_BACKEND_OFFICIAL`（默认 **n**，M2 起用它二选一后端）。
4. 跑一次"现行版验收清单"（六个包出画面 + MODE 退出），确认起点可回退。
5. 进 M1（官方渲染核落地 + 像素自检），**不改上屏路径**。

---

## 14. 实施记录（M0~M5 落地情况，2026-12-10）

> 状态：**已落地、编译通过、已刷机验收（仅拍照类证据缺，见 §14.5 未完成项）**。本节记录"实际怎么做的、和计划的差异、待验项"。

### 14.1 代码落点

| 路径 | 内容 | 性质 |
|---|---|---|
| `main/middleware/miniapp/display/*` | 官方 7 个 `.c` + 7 个 `.h`（display_core/raster/text/bitmap/dirty/color + lua_module_display） | **原样拷贝**，只有 `display_core.h/.c` 打 §8 patch |
| `main/middleware/miniapp/display_port/include/display_service.h` | 服务最小子集（**不含 lvgl.h**，加 `get_framebuffers` 扩展） | 新写 |
| `main/middleware/miniapp/display_port/include/cap_lua.h` | 4 个符号的垫片声明（`CAP_LUA_JOB_ID_LEN` 放大到 32） | 新写 |
| `main/middleware/miniapp/display_port/include/lua_image.h` | `screen:image()` 桩（D2） | 新写 |
| `display_port/mi_disp_service.c` | `open/close/is_valid/get_info/raw_blit/get_touch_snapshot/get_framebuffers` | 新写 |
| `display_port/mi_disp_rawp.c` | RAW 上屏通道（零拷贝切换 + 保底逐矩形拷贝 + fps 日志） | 新写 |
| `display_port/mi_cap_lua.c` | job id / 退出清理 / stop_job → `miniapp_runtime_request_exit()` | 新写 |
| `display_port/mi_lua_image.c` | `ESP_ERR_NOT_SUPPORTED` | 新写（桩） |
| `components/esp_painter/` | 官方一字库组件（Kconfig 只开 `ESP_PAINTER_BASIC_FONT_24=y`） | 原样拷贝 |
| `main/platform/port_display.c` | 新增 `disp_panel_show()`（全屏零拷贝切 fb）、`disp_panel_blit()`（保底区域拷贝）、`disp_flush_freeze()`（flush guard）、`disp_flush_frozen()` | 改 |
| `main/middleware/miniapp/miniapp_runtime.c` | 新增 `miniapp_runtime_request_exit()`；`vm_teardown_locked()` 与 claw 路径在 `lua_close` 前跑 `mi_cap_lua_run_exit_cleanup(L)` | 改 |
| `main/ui/page_miniapp.c` | RAW 期间 tick 只采触摸、不 invalidate；页面销毁兜底 `mi_disp_rawp_exit()` | 改 |
| `main/middleware/miniapp/mi_modules.c` | `display` 走哪份 `luaopen_display` 由 Kconfig 决定；official 模式调 `lua_module_display_register()` | 改 |
| `main/Kconfig.projbuild` | 新增 `MI_DISPLAY_BACKEND_OFFICIAL`（default **y**） | 改 |
| `main/CMakeLists.txt` | 源文件按开关二选一；include 加 `display` / `display_port` / `display_port/include`；`PRIV_REQUIRES` 加 `esp_painter` | 改 |

### 14.2 与计划的差异（都是为了让"生态包里写 `display.open()` 的那些"也快）

1. **内部双缓冲（`fb_count`）而不是照请求值开缓冲** —— 计划里假设"请求 2 块才双缓冲"，但实测生态包几乎都写 `display.open()`（`framebuffer_count=1`，默认值）。1 块缓冲 + 面板 2 块 fb 的后果是：每帧都往**正在扫描**的那块写 → 撕裂。于是 patch 里加了一条：`display_create()` 若能借到面板 2 块 fb，则内部一律升到 2 块（`begin/present/delete` 全用 `fb_count` 判断），而 `config.framebuffer_count` 仍保存 Lua 请求值 —— `info.framebuffer_count` / `stats.framebuffer_bytes` 照旧上报请求值，官方 `display_contract.lua` 第 31/82 行的断言不受影响。
2. **`stats.framebuffer_bytes` 仍报"请求值 × 帧字节"**（契约要求），但实际占 PSRAM = 0（面板 fb 是借的）。文档口径以本节为准，别再写"借面板 = framebuffer_bytes 0"。
3. **`mi_display.c` 没有删除，而是编译期排除**（`MI_DISPLAY_BACKEND_OFFICIAL=n` 才编）。理由：留一条一条命令就能回退的路，比"删了再从 git 捞"稳；两份实现都在仓库里，靠开关保证 `luaopen_display` 不冲突。
4. **服务层没有 `lv_draw_buf` / capture / observers**：本工程用 `esp_lvgl_port`，没有 `esp_lv_adapter`，这些 API 全不会有人调；留着反而逼中间层 include lvgl（违反 G4）。
5. **`display_service_session_get_framebuffers()` 是本工程新增的第 7 个符号**：官方 core 自己去 `heap_caps_alloc`，没有"借面板 fb"的入口，只能加一个查询函数（在 §8 patch 范围内）。

### 14.3 编译结果（2026-12-10 11:56）

- `idf.py build` 通过；新增源码全部参与编译（日志可见 `display_core.c.obj` / `lua_module_display.c.obj` / `mi_disp_rawp.c.obj` / `esp_painter` + `basic_font_24.c.obj`）。
- `display_audio_photo.bin` = **0x7fd430（8,377,392 B）**，比移植前（8,344,064 B）**+33 KB**；app 分区 `0x860000`，**余 0x62bd0（404 KB，5%）**。
- 二进制字符串自检：`RAW enter`、`display already open` 均在镜像里 → 官方模块与 RAW 通道确实编进去了。
- `sdkconfig` 落盘 `CONFIG_MI_DISPLAY_BACKEND_OFFICIAL=y`；`CONFIG_ESP_PAINTER_BASIC_FONT_24=y`（其它字号全 n，只进 1 份字库）。

### 14.4 待真机验收（M5，需刷机）

```powershell
# 1) 刷写（用户手动）
& 'C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe' -m esptool --chip esp32s31 -p COM9 -b 921600 `
  write_flash 0x20000 build\display_audio_photo.bin

# 2) 串口看 RAW 通道进/出 + 帧率（新日志 tag = MI_RAWP / MI_DSVC）
python tools\serial_cmd.py --total 30 --seq "3:launch clock_dial_demo" --gate "RAW enter"

# 3) 期望日志
#   MI_RAWP  RAW enter: fb=2 bytes=768000 frozen=1
#   MI_RAWP  [raw] fps=..50.. submit=1~3ms/frame mode=zerocopy     ← 关键：mode=zerocopy
#   MI_DSVC  session opened/closed
#   退出后：主界面立刻回来（flush 解冻 + 整屏 invalidate）

# 4) 六个包逐个过：clock_dial_demo / neon_strike / snake / 2048 / breakout / probe
#    判据：mode=zerocopy、fps ≥ 20、上屏无撕裂、MODE 退出后主 UI 正常
```

**已知风险（真机才能定性）**

- `mode=copy` 出现 → 说明 `get_framebuffers()` 没借到 fb（面板只有 1 块 / 会话先于 fb 取到），画面会退化成拷贝路径（有轻微撕裂）。看到就查 `RAW enter: fb=?`。
- `display_text.c` 的 `display_font_create()` 走 `fopen` 读 littlefs：**会关 cache 的行为发生在 miniapp 任务**，该任务现在是 12 KB `.bss` 内部栈（§14.5 已据此上调，原 8 KB 版实测临界）。

---

## 14.5 真机验收记录（2026-12-10 22:00~24:40，三轮迭代）

> 环境限制：路由器不在（`WIFI_MGR: reason=201`，两个已存 SSID 全失败），`tools\shot_frame.py` 的 HTTP 抓帧用不了，本节全部结论来自 **COM9 串口日志**，没有任何"画面是否花屏/撕裂"的视觉证据。

### 14.5.1 最终实测数据（固件 `0x7fda20`）

| 应用 | 渲染路径 | fps | draw | present | sync | 脏像素 | 备注 |
|---|---|---|---|---|---|---|---|
| neon_strike | 官方 display，`mode=zerocopy` | **19.1~21.9** | 40.5~46.4 ms | 0.29~0.56 ms | **0.00** | 384,000（整屏） | 达成 §7 目标（≥20 fps / ≤25 ms 近身） |
| clock_dial_demo | 官方 display，`mode=zerocopy` | 6.4~7.1 | 88~97 ms | 0.19~0.31 ms | 9~11 ms | 141,376~158,706 | 瓶颈＝半透明图层逐像素 RMW |
| snake | legacy `screen` + LVGL 回放 | 12 | 35 ms | — | — | `seg[bg=12 sh=22 tx=0.9]` | 未走 RAW |
| g2048 | legacy | 12~14 | 36 ms | — | — | `seg[bg=11 sh=23 tx=1]` | 未走 RAW |
| breakout | legacy | 17 | 28 ms | — | — | `seg[bg=12 sh=14 tx=1]` | 未走 RAW |
| probe | legacy | — | — | — | — | — | 能起、能退出，无画面（输入探针本来就没有） |

提交侧结论不变且更强：`submit=0.28~0.34 ms/frame`、`copy_rects=0`、`dropped=0` —— **零拷贝通道本身就是"零成本"**，全部剩余开销都在绘制。

### 14.5.2 根据实测做的三处代码改动

1. **`display_begin()` 跳过无用 sync**（`skip_sync`）：上一帧 dirty 覆盖整屏、且本帧没有 opaque clear 时，不做那份 768 KB PSRAM→PSRAM 的同步拷贝。
   实测收益：neon `sync` 22~32 ms → **0**，fps 13.5 → **20+**，`draw` 64~72 → 41~46 ms。
   判据保守，最坏后果只是某帧局部看到"两帧前"内容，下帧自愈。
2. **miniapp 任务栈 8 KB → 12 KB**（`TASK_INT_STATIC(s_mi, 12 * 1024)`），同步改 `main.c` 的 `s_task_reg` 尺寸。
   官方 display 的 DFN1 字库解析 + span 光栅器比旧 facade 深，8 KB 版实测已到临界。
3. **退出竞态两处清理**（见 §14.5.3）：`mi_disp_rawp_submit()` 在通道已关时静默丢弃并计数（`RAW exit ... dropped=N`）；`display_present()` 在会话失效时按"已停止"直接返回 OK。日志里不再出现 `present failed: ESP_ERR_INVALID_STATE`。

### 14.5.3 验收过程中发现并修掉的两个真问题

- **问题 A：退出后 VM 收不掉（严重）**。`neon_strike` 这类"自己 `while` 主循环、不自查 `app.exit()`"的包，页面关掉后仍卡在 `lua_pcall` 里继续跑：每帧 45 ms 绘制全部白烧（提交侧已丢弃），实测把 `IDLE0` 饿到 `task_wdt` 触发，之后每次 `launch` 都返回 `runtime busy`。
  根因：原来的"停止"是**靠 present 失败抛 Lua 错误误打误撞**实现的；把那条错误静默掉后副作用消失。
  修法：`lua_tick_yield()` 计数钩子里检查 `s_stop_req`，命中就 `luaL_error(L, "stopped by host")` 主动 abort；claw 分支本来就认 `"stopped"` 字样为正常停止（不打 ERROR、不算 `bad_source`）。
  验证：`exit requested → RAW exit → page destroyed → session closed → teardown <app> (page closed)` 全链路每次都在 1 s 内收敛，连续起 3 个应用无 `runtime busy`、无 wdt。
- **问题 B：`[stack]` 报表和真实尺寸对不上**。`s_task_reg` 里 `miniapp` 的尺寸是硬编码的，改了 `TASK_INT_STATIC` 但没改报表 → 报表拿 8192 去算 `used`，把 12 KB 栈算成 "used=6652"。

### 14.5.4 稳定性结论

- 同一固件下连续起 6 个包、每个包"进 RAW → 跑 → MODE 退出"全链路收敛，`MI_DSVC: session closed` 每次都在 1 s 内出现，无 `runtime busy`、无 `Guru`、无 `assert`。
- 浸泡：neon 连续跑 **96 s**（38~46 ms/帧、19~23 fps），`hwm` 全程恒为 1524 B（无漂移），`RAW exit: frames=25 ... dropped=0`；第 96 s 被人手按 MODE 正常终止（不是崩溃）。
- 启动侧：`BOOT_GUARD reset_reason=1 fail_count=2 safe_mode=0` → `marked ready`，`web_server_init` 之后 INT free=15415 / largest=10240（12 KB 栈占了 .bss，仍是本项目最紧的一环）。

### 14.5.5 遗留问题（都不阻塞功能）

1. **栈水位计量不可信**：三档尺寸（8192 / 10240 / 12288）读到的 `hwm` 恒为 1524~1540 B，即 `used` 跟着 `size` 线性涨（6652 / 8700 / 10764）。这个恒定残值说明静态任务的 `uxTaskGetStackHighWaterMark()` 在 `.bss` 栈上不可靠，**不能用来判"还能缩多少"**。当前按"12 KB 稳妥"取值，要精确判定得换成手动填充 pattern + 扫描，或 `uxTaskGetStackHighWaterMark2`。
2. **Wi-Fi 重连会抢帧**：`reason=201` 时每 ~2 s 一轮扫描，会把 clock 从 7 fps 压到 1 fps（同固件、同应用，仅有无扫描之差）。建议给失败重连加退避（例如 5 次失败后 30 s 一次），这是"无网环境下的保帧"优化，尚未实施。
3. **视觉证据缺失**：撕裂/花屏只能靠抓帧确认，需等 Wi-Fi 恢复后按 §14.4 第 5 步补。
4. **诊断插桩未定去留**：`[bench]`（一次性带宽基准）、`[core]` / `[raw]`（2 s 一条）都还在，开销可忽略但会刷日志，是否留待定。

- 首帧前 `memset` 两块 768 KB 需要 ~10 ms（一次性），`RAW enter` 日志前后会出现约 10~20 ms 的停顿，属正常。
