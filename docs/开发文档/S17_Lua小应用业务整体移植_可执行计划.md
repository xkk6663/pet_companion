# S17 Lua 小应用业务整体移植 — 可执行计划

> 状态：**已拍板，待实施**
> 拍板结论（2026-12-09）：
> 1. SD 卡小应用采用 **“就地跑”**（`/sdcard/apps/<id>/` 直接作为注册根，不先拷进 littlefs）；
> 2. 运行时渲染采用 **display facade**（在 `miniapp_screen` 场景模型上扩位图/裁剪/字体，不移植 esp-claw 的 `display_raster`，不与 LVGL 抢面板）；
> 3. 商店使用 **独立页 `page_store`**（不挤进 APPS 列表的二级视图）；
> 4. 图标统一 **64×64**（列表行高 72，缓存 LRU 8 张 ≈ 64 KB）。
>
> 范围：设备端 `main/middleware/miniapp/`、`main/ui/tab_apps.c`、新增 `main/ui/page_store.c`、
> `main/middleware/net/web_server.c`、
> 新增 `main/middleware/miniapp/display/` 与 `main/middleware/miniapp/catalog/`；云端不在本期（已有 `/apps/*` 通路）。
> 对照对象：`espressif/esp-claw`（本机 `C:\Users\xiao1\Desktop\esp32\esp-claw`）与生态站 `https://skills-lab.esp-claw.com`。

---

## 0. 结论与范围

| 问题 | 结论 | 依据 |
|---|---|---|
| 包格式/清单/安装协议能否互通 | **已经互通**，S16 已落地，本期不改 | S16 附录 E；`miniapp_store.c` staging/commit |
| SD 能否“无缝读取并运行” | **能**，需把 `/sdcard/apps` 升为注册根（当前只是导入源） | `miniapp_store.c:604-612` 只扫 DATA/ROM/legacy；`resolve_dir` 只查 DATA/ROM |
| 能否从乐鑫生态拉取 | **能**，生态站是纯静态 HTTPS，无需鉴权；目录 27 包 / 4.77 MB | 实测 `GET /raw/apps-data.json` = 200 / 27,230 B |
| 生态包能否直接跑 | **分两类**：`display+delay` 系（抽样 9/10）补 facade 后可跑；`lvgl` 系（如 `jump_prince_game`、`app_store`、`voice`）本期不跑 | 抽样 `require` 结果；`lua_module_lvgl` 6,367 行 |
| 本期是否搬 `system_ui` / `lvgl` 模块 | **不搬**（33 万字节 UI + 6.4k 行模块，收益不匹配） | — |

**本期目标（可验收的一句话）**：设备能从 SD 直接列出/启动一个 esp-claw 风格包；能从生态站浏览目录、断点续装一个包到 SD；装完能在屏幕上跑 `display+delay` 类应用（`fruit_slice` 为验收对象）。

**不在本期**：`lvgl` 模块、`imu/audio` 完整版（`audio` 先做可用桩）、per-app storage 配额、sha256/回滚、云端改动。

---

## 1. 事实基线（全部来自源码，不是推测）

### 1.1 esp-claw：应用侧契约

| 事实 | 位置 |
|---|---|
| 包 = `apps/<id>/{launcher.json, scripts/, assets/}`；`launcher.json` ≤4096 B；`entry` 必须存在且 `.lua` | `components/common/app_registry/src/app_registry.c:27,179-263` |
| 双根：DATA（可写，优先）/ SYSTEM（只读）；同 id DATA 覆盖 SYSTEM | 同上 `:355-362`；`application/edge_agent/main/main.c` 注册顺序 |
| 商店安装 = 取 `_metadata.json` → 逐文件下载 → 复检 → staging → 原子切换 | `.../system/apps/app_store/scripts/store_worker.lua:88-215` |
| 生态目录 = `GET {server}/raw/apps-data.json`；包清单 = `GET {server}/raw/apps/<id>/_metadata.json`；默认 server `https://skills-lab.esp-claw.com`，可在设置里改 | `app_store.lua:10`、`store_worker.lua:128-157` |
| 续传是**文件级**（原站不回 `Range`）：`progress.json` 记录已完成文件 | `store_worker.lua:159-177` |

### 1.2 esp-claw：`display` Lua API（facade 必须逐条对齐）

模块表：`display.open()`、`display.color(r,g,b[,a])`、`display.load_font(path)`
屏幕方法（`lua_module_display.c:673-683`）：
`info / stats / close / begin / present / save / restore / translate / clip / fill_rect / stroke_rect / line / fill_circle / stroke_circle / arc / fill_round_rect / stroke_round_rect / fill_triangle / touch / image / blit / text / measure_text`

关键语义（实现时不能猜）：

| 方法 | 语义要点 | 源码 |
|---|---|---|
| `begin{clear=}` | 每帧开始；`clear` 为颜色则整屏填充 | `:365-378` |
| `present{full=}` | 提交一帧（脏区由实现决定） | `:380-389` |
| `clip(x,y,w,h)` / `save()` / `restore()` | 裁剪栈 + 坐标系平移栈 | `display_core.c` |
| `blit(x,y,bytes,{width,height,format})` | `format∈{rgb565,rgb888,bgr888}`；**字节数必须等于 w*h*bpp**，否则报错 | `:558-582` |
| `image(x,y,img,opts)` | `opts.mode∈{raw,contain,cover,stretch,crop}` + `opacity` + `source{x,y,width,height}` | `:520-604` |
| `text(left,top,text,{font,color})` | `left` 是**已算好的左边界**（居中/右对齐由调用方用 `measure_text` 自己做） | `:662-671` |
| `measure_text(text,{font,color})` → `w,h` | 字宽来自字体 advance，不是估算 | `:647-660` |
| `touch()` → `{points={{id,x,y},…}}` | 快照，不消费；`count` 可 0 | `:501-517` |
| 字体文件 `.dfn` | `DFN1`：头 4B magic + ascent/descent/default_advance/count/fallback；每条字形 `codepoint,bitmap_offset,advance,x_offset,y_offset,width,height`；字形 1bpp 行对齐 MSB-first | `display_text.h:20-22` |

### 1.3 esp-claw：应用实际用到的其它模块

`fruit_slice`（设备上的真实包，本地备份在 `esp-claw/logs/fruit_*.lua`）：
- `main.lua`：`debug.getinfo` 求包目录、`loadfile` 载同目录 `game/view/sound.lua`、`require("display/system/delay/storage/json")`、`storage.join_path`、`json.decode/encode`、`collectgarbage`、`<close>` 变量、`xpcall`、`delay.delay_ms` 阻塞循环。
- `view.lua`：`io.open(dir.."/assets/*.spr","rb")` + `string.unpack("<c4I2I2I2")` 自行解包精灵；`display.load_font(dir.."/assets/ui-NN.dfn")`；`screen:blit/text/fill_*`。
- `sound.lua`：`require("audio")` → `audio.open_output()` / `audio.player()` / `player:play(path)` / `poll/stop` / `output:write(pcm)`；**整体包在 `pcall` 里，失败只 warn**（所以 audio 可以先给桩）。

模块 API 事实：
- `delay`：`delay.delay_ms(ms)`（分段 100ms 检查 stop）、`delay.delay_periodic(ms)` → `:wait()/:reset()`（`lua_module_delay.c`）。
- `storage`：`get_root_dir / join_path / exists / stat / mkdir / write_file / read_file / listdir / remove / remove_tree / rename / get_free_space / get_app_setting / set_app_setting`。
- `json`：`encode / decode`。
- `system`：`millis / uptime` + 内存/任务信息。

### 1.4 pet_companion：现状与约束

| 事实 | 位置 |
|---|---|
| 根：`/littlefs/apps`（DATA）、`/littlefs/apps_rom`（ROM）、`/littlefs/miniapp`（legacy） | `miniapp_store.h:43-47` |
| 扫描只含 DATA/ROM/legacy，**不含 SD**；`resolve_dir` 只查 DATA/ROM | `miniapp_store.c:604-612, 640-680` |
| `mi_store_load()` 只读 **entry 单脚本**，多文件包里的 `require("game")` 无处加载 | `:784-812` |
| 提交目标是 DATA：`mi_pkg_commit → commit_root(id, MI_STORE_ROOT)` | `:1100-1103` |
| 上限：文件 ≤16、单文件 ≤64 KB、整包 ≤96 KB | `miniapp_store.h:55-57` |
| 模块白名单是**静态表**（screen/input/touch/sound/app/table/string/math/utf8/_G） | `miniapp_store.c:1132-1147` |
| VM 只开 base/table/string/math/utf8，`dofile/loadfile/load/require` 置 nil | `miniapp_runtime.c:578-597` |
| Lua 堆 256 KB（PSRAM）；任务栈 8 KB（**必须内部 RAM**）；节拍 20 ms | `:41-48` |
| 驱动模型：`on_start` + `on_tick(dt)` 回调；`args` 已注入 | `:850-872, 655-667` |
| 屏幕场景：128 图元 / 40 文本 / 单条 127 B；图元只有 rect/circle/line/arc/text，**无 blit** | `miniapp_screen.h:31-33, :33-36` |
| 宿主页：DRAW_MAIN + 26 ms 上屏 timer；触摸从 indev 轮询 → `miniapp_touch_push` | `page_miniapp.c:42-47, 73-95` |
| LVGL **9.6.0**（含 `lv_draw_image`、`lv_draw_triangle`）；面板 800×480 RGB565 | `managed_components/lvgl__lvgl/library.json`（`"version": "9.6.0"`）；`tab_apps`/recovered apps 的 800×480 |
| SD 挂载点 `/sdcard`（VFS FAT） | `middleware/periph/sdcard_service.h:31` |
| 已有端点：`/api/apps/{list,launch,remove,install,publish,sd,import}`；上传 `/api/upload?dir=`（白名单目录） | `web_server.c:2424-2430, 810, 957` |

### 1.5 生态站实测（2026-12-09）

- `GET /raw/apps-data.json` → **200，27,230 B，27 个 app**；整站包体 **4.77 MB**，中位 **47.4 KB**，最大 **1.45 MB**（`mosaico-musical`）。
- 抽样 10 包的 `require`：
  `snake / dino / flappybird / neon_strike / game_2048 / game_of_life / clock_dial_demo` → `display + delay`（部分 `system`）；
  `balance_ball` → `display + delay + imu + system`；`pocket_aquarium` → `display + delay + storage + json + audio + imu + system`；
  `jump_prince_game` → `display + delay + storage + lvgl + system`。
- 结论：**`display + delay` 是生态游戏的最大公约数**，facade 的收益=生态 27 个包里的绝大多数游戏；`lvgl` 是少数。
- 体积现实：`fruit_slice` 561 KB / 56 文件、`pocket_aquarium` 702 KB —— 与当前 96 KB 包上限/512 KB internal 配额**正面冲突**，这也是“SD 就地跑”的必要性来源。

---

## 2. 目标架构

### 2.1 存储与注册（SD 就地跑）

```
/sdcard/apps/<id>/            ← 新增：一等注册根（可写、可直接启动）
    ├ launcher.json
    ├ scripts/*.lua
    └ assets/*.spr|*.dfn|*.pcm|icon.jpg
/littlefs/apps/<id>/          ← 原有 DATA 根（默认安装目标，小包优先）
/littlefs/apps_rom/<id>/      ← 固件内置，只读
/littlefs/miniapp/            ← legacy，只读兼容（保留到 P3 清理）
```

- **优先级**：`DATA > SD > ROM > legacy`（同 id 时前者 shadow 后者；UI 标注 `sd`/`builtin`/`legacy`）。
- **安装目标**（`POST /api/apps/install` 新增 `target=auto|internal|sd`，默认 `auto`）：
  `auto` 规则：SD 可用且 `total_size > 64 KB` → SD；否则 → internal。包体超 `MI_APP_MAX_PKG_BYTES(SD)` 时只允许 SD。
- **删除**：只删“实际所在根”；`apps_rom` 一律拒绝（`readonly_app`）。
- **备份语义调整**：只有 **internal** 包镜像到 `/sdcard/apps/backup/<id>/`（换卡/清盘可补装）；SD 包不镜像（它本来就在卡里）。
- **热插拔**：`sdcard_service` 挂载成功回调里 `mi_store_notify_changed()`；`tab_apps` 只在自己活跃时重扫（沿用现有 `reload_store` 语义）。
- **上限放宽**（按目标根区分）：

| 常量 | internal | SD |
|---|---|---|
| `MI_APP_MAX_FILES` | 16 | **64** |
| `MI_APP_MAX_BYTES`（单文件） | 64 KB | **512 KB** |
| `MI_APP_MAX_PKG_BYTES` | 96 KB | **4 MB** |

### 2.2 运行时双模式（不改线程纪律）

```
拉 entry → 编译 → 执行 chunk（顶层代码）
                ├─ 顶层返回后存在全局 on_tick  →  legacy 模式：on_start + 20ms on_tick 循环
                └─ 不存在 on_tick              →  claw 模式：chunk 自己就是主循环（delay 阻塞合法），返回即退出
```

- 判据用**执行后的全局 `on_tick` 是否存在**，不依赖清单字段（生态包没有 `runtime` 字段）。
- 两种模式共用：同一个 `miniapp_task`（8 KB 内部栈）、同一个 VM、同一套触摸/按键环形缓冲、同一个 `page_miniapp` 宿主页。
- `page_miniapp` 退出时置 stop 标志；`delay.*` 与 `screen:*` 每帧检查 → 触发 `lua_error("stop requested")`（与 esp-claw 的 `cap_lua_runtime_stop_requested` 等价）。
- **触屏**：claw 模式应用自己 `screen:touch()` 轮询；legacy 仍用 `touch.pop()`。同一次运行只有一个消费者，不会抢。

### 2.3 display facade 数据流

```
Lua (miniapp_task)                 scene (PSRAM)                LVGL (UI 线程)
  display.open()  ───────────────►  打开会话/尺寸
  begin/clear     ───────────────►  清 pending 场景
  fill_*/line/arc/blit/text ─────►  追加图元（blit 拷进 frame arena）
  present()       ───────────────►  pending → visible（互斥量）
                                                     page timer(26ms) → take_dirty → invalidate
                                                     DRAW_MAIN → miniapp_screen_render(layer)
```

- **不改**已跑通的“Lua 不碰 LVGL、LVGL 不碰 Lua”纪律；`blit` 的数据**必须拷贝**进 frame arena（Lua 字符串随时可能被 GC 移动/释放）。
- 图元扩展：`MI_SHAPE_BLIT`（rgb565 缓冲 + w/h + opacity）、`MI_SHAPE_TRI`（三点；LVGL `lv_draw_triangle` 对任意三角形支持有限，退化路径=扫描线矩形，最多 64 条）。
- 文本：`text(left,top,text,{font,size,color})` + `measure_text` 走 **DFN1 字体**（新建 `display` 目录内 `mi_dfn.c`：解析头/字形表、按需取 1bpp、给出 advance），渲染用自建 `lv_font_t`（`get_glyph_dsc`/`get_glyph_bitmap` 读 DFN 数据，格式 `A1`），保证与 esp-claw 排版一致；DFN 缺失时回退现有 `lv_font_cn_20/montserrat_14` 并记录 warn。

---

## 3. 接口契约（本期要交付的 Lua 面）

### 3.1 模块注册（新增 `mi_modules.c`）

- 统一注册表 `mi_module_registry`：`{name, luaopen_fn}`；`require(name)` 查表；`mi_pkg_check_modules()` 的白名单**改为查这张表**（不再硬编码）。
- 本期注册：`display / delay / storage / json / system / thread?（不做）/ audio(桩)`。
- `require` 语义：先查模块表；再查**包内脚本**（`<app_dir>/scripts/<name>.lua`，其次 `<app_dir>/<name>.lua`），路径必须规范化且仍在 `app_dir` 内；禁止 `..`、绝对路径。
- `loadfile`/`dofile` 恢复为受限版本：仅允许 `app_dir` 内 `.lua`（供 `fruit_main.lua` 的 `loadfile(dir.."game.lua")` 使用）。
- `io.open` 恢复**只读**子集（`"rb"`, `read`），路径限制在 `app_dir` 内；`io.write` 仍禁用（写走 `storage`）。
- `debug.getinfo` 恢复（只暴露 `source`/`currentline`/`what`；`debug.sethook` 等仍禁）。
- `string.unpack/pack` 是 Lua 5.4 标准库，本来就有（`luaopen_string` 已开），无需改。

### 3.2 `display` 方法覆盖矩阵（P2 必须全绿）

| 方法 | 本期 | 实现备注 |
|---|---|---|
| `open/close/info/stats` | ✅ | `info` 返回 `width,height,pixel_format="rgb565",touch_available=true` |
| `begin/present` | ✅ | 复用 `miniapp_screen_begin/present` |
| `save/restore/translate/clip` | ✅ | 场景层加裁剪栈（4 层）+ 偏移栈；clip 用 `lv_area_intersect` 双重裁剪 |
| `fill_rect/fill_round_rect/fill_circle/stroke_rect/stroke_circle/line/arc` | ✅ | 映射现有 `MI_SHAPE_*`；`stroke_*` 用双矩形/双弧线实现 |
| `fill_triangle` | ✅ | 优先 `lv_draw_triangle`；不支持则扫描线矩形 |
| `blit` | ✅ | `MI_SHAPE_BLIT` + frame arena 拷贝；`format` 只收 rgb565（其余报错） |
| `image` | ✅（mode 只做 `raw`/`stretch`） | 走 `blit` + 采样；`contain/cover/crop` 返回 `nil, err` |
| `text/measure_text` | ✅ | DFN1 → `lv_font_t`；缺字体回退 |
| `touch` | ✅ | 读 `miniapp_touch` 环形缓冲快照，返回 `{points={...}}` |
| `load_font` | ✅ | 返回 userdata（持 DFN 句柄，`__gc/__close` 释放） |

### 3.3 包内资源与 args

- `launcher.json.args` 已注入（现状保留）。
- `assets` 只通过 `io.open` + `display.load_font` 读取（等价 esp-claw；`fruit_slice` 就是这么做的）。
- `.spr` 由 Lua 自己解包（`view.lua` 已有实现），C 侧**不做** `.spr` 解析。

---

## 4. 文件级改造清单

### 4.1 SD 就地跑（P1）

| 文件 | 改动 | 规模 |
|---|---|---|
| `main/middleware/miniapp/miniapp_store.h` | 新增 `MI_STORE_SD_APPS "/sdcard/apps"`、`MI_PKG_ROOT_SD`、分区常量（internal/SD 两套上限）；`mi_app_info_t` 增 `on_sd` 标志；新增 `mi_store_notify_changed()`、`mi_pkg_begin_ex(id, root)`、`mi_pkg_commit_ex(id, root, err, cap)`、`mi_store_remove_ex(id, root)` | 小 |
| `main/middleware/miniapp/miniapp_store.c` | `scan_root` 增 SD（顺序 DATA → SD → ROM → legacy）；`resolve_dir` 按同一顺序查；`mi_store_load` 用 `resolve_dir` 返回的根读 entry；`mi_pkg_*` 拆成带 `root` 参数的内部实现（现有对外签名转调 internal）；`sd_mounted()` 已存在（`stat("/sdcard")`），直接复用；`mi_store_import_from_sd` 增加“保留在 SD 直接登记”模式（不拷贝） | 中 |
| `main/middleware/miniapp/miniapp_runtime.c` | 安装目标决策（`auto/internal/sd`）；下载临时目录按 root 选择；commit 调 `_ex`；`miniapp_runtime_install_pkg()` 增 `target` 参数 | 中 |
| `main/middleware/net/web_server.c` | `/api/apps/install` 解析 `target`、`root`；`/api/apps/list` 输出 `on_sd/builtin/legacy`；`/api/apps/remove` 支持 `root`；`/api/apps/publish` 改成真正校验+重扫（现在是别名到 launch，属既有 bug） | 中 |
| `main/ui/tab_apps.c` | 列表显示来源标签（`SD`/`内置`/`legacy`）；删除确认文案区分根；重扫触发点加 SD 挂载事件 | 小 |
| `main/middleware/periph/sdcard_service.c` | 挂载/卸载后回调 `mi_store_notify_changed()`；只在真正 ready 时回调 | 小 |

### 4.2 生态目录 + 断点续装（P1/P2 边界）

| 文件 | 改动 | 规模 |
|---|---|---|
| **新增** `main/middleware/miniapp/catalog/miniapp_catalog.h/.c` | `mi_catalog_refresh(url)`：GET `raw/apps-data.json`（30 s 超时、`Connection: close`、`Accept-Encoding: identity`）→ 落 `/sdcard/cache/catalog.json`（无 SD 时 `/littlefs/cache`）→ cJSON 过滤 `kind=="app"`；`mi_catalog_list()`；`mi_catalog_install(id, target)`：GET `_metadata.json` → 校验 `files[]`（保底 `launcher.json`）→ **逐文件下载**，每成功一个写 `<staging>/.done/<rel>` 标记 → 全齐后 `mi_pkg_commit_ex`；失败重试 4 次（250/500/1000 ms 退避）；`mi_catalog_progress(id, &done, &total, &bytes)` | 大（约 700 行） |
| `main/middleware/net/web_server.c` | 新增 `GET /api/apps/catalog`（返回缓存或 202 + `refresh_token`）、`POST /api/apps/catalog/refresh`、`POST /api/apps/store_install {id,target}`、`GET /api/apps/store_status {id}` | 中 |
| **新增** `main/ui/page_store.c/.h` | **独立页**（`Page_t Page_Store`，`create/destroy` 与 `page_manager` 契约一致；`PAGE_STACK_MAX 8` 栈式导航，`PageManager_Back()` 即回 APPS）：顶部“应用商店 / 刷新目录”，列表行=64×64 图标 + 名称 + 作者/大小 + 状态；行内安装按钮 → 进度条（200 ms 轮询 `store_status`）→ 完成/失败态；断点续装提示“已下载 x/y”；离线/刷新失败/目录为空三态 | 中（约 550 行） |
| `main/middleware/miniapp/miniapp_store.c` | `module_supported()` 改为查 `mi_module_registry`（见 4.3） | 小 |

> 下载耗时事实：55–56 文件约 13 分钟（每文件一条 HTTPS）。UI 必须显示“文件 x/y + bytes”，并提供暂停；暂停=置 cancel 标志，已写文件保留（`.done` 标记生效）。

### 4.3 运行时：claw 模式 + 沙箱 + 模块（P2）

| 文件 | 改动 | 规模 |
|---|---|---|
| **新增** `main/middleware/miniapp/lua/mi_modules.h/.c` | 模块注册表 + `require` 解析（模块表→包内脚本）+ `loadfile/dofile` 受限实现 + `io.open` 只读沙箱 + `debug.getinfo` 最小暴露 + 路径规范化（`realpath` 不可靠，用字符串规范化 + `app_dir` 前缀校验） | 中（约 400 行） |
| **新增** `main/middleware/miniapp/lua/mi_lua_storage.c`、`mi_lua_json.c`、`mi_lua_system.c`、`mi_lua_delay.c`、`mi_lua_audio_stub.c` | 按 3.1 契约提供模块；`mi_lua_storage` 直接照 `lua_module_storage.c`（497 行）改写为固定 root=`/littlefs`、路径限制；`json` 直接 cJSON；`delay` 参照 `lua_module_delay.c`（125 行）但 stop 检查用 `miniapp_runtime_stop_requested()` | 中（约 700 行） |
| `main/middleware/miniapp/miniapp_runtime.c` | `open_controlled_libs()` 增加模块注册 + 恢复受限 `loadfile/require/io/debug`；`do_install/launch` 编译后**执行 chunk**，再按 `on_tick` 是否存在分流（2.2）；`vm_build` 增加 `app_dir` 上下文（供沙箱）；Lua 堆预算 `MI_LUA_BUDGET` 按模式调整（claw 模式 512 KB，见 §6） | 中 |
| `main/middleware/miniapp/miniapp_runtime.h` | 新增 `miniapp_runtime_stop_requested()`、`miniapp_runtime_current_dir()`、`miniapp_runtime_mode()` | 小 |

### 4.4 display facade（P2）

| 文件 | 改动 | 规模 |
|---|---|---|
| **新增** `main/middleware/miniapp/display/mi_display.h/.c` | `luaopen_display` 全套 24 方法；会话上下文（屏幕尺寸、裁剪栈、偏移栈）；`begin/present` 桥到 `miniapp_screen`；`touch` 读环形缓冲 | 大（约 600 行） |
| **新增** `main/middleware/miniapp/display/mi_dfn.h/.c` | DFN1 解析（头/字形表/位图区）、按 codepoint 查字形、构造 `lv_font_t`（`get_glyph_dsc`/`get_glyph_bitmap`，格式 A1/A8）、`measure_text` | 大（约 450 行） |
| `main/middleware/miniapp/miniapp_screen.h/.c` | 新图元：`BLIT`（缓冲+宽高+opacity）、`TRI`（三点）；容量 128→**256** 图元、40→**64** 文本；新增 `miniapp_screen_blit_copy(...)`（拷进 frame arena 并返回槽位）；`take_dirty` 覆盖新图元；`render` 增加 `lv_draw_image`/`lv_draw_triangle` 分支 | 中（约 300 行） |
| `main/middleware/miniapp/miniapp_screen.h` | 新增 `miniapp_screen_arena_reset(bytes)`、`miniapp_screen_arena_used()` | 小 |
| `main/ui/page_miniapp.c` | 退出时置 stop 标志（已有 `s_exit_req`，需桥到 runtime）；`MI_FRAME_MIN_MS` 保持 26 ms；日志加 `mode=claw/legacy` | 小 |

### 4.5 图标、APPS 列表与商店入口（P1）

| 文件 | 改动 |
|---|---|
| `main/ui/tab_apps.c` | 行高 64 → **72**（容纳 64×64 图标）；列表高度 330 → **352**（tab 内容区 = 480 − 48(tabbar) − 2×14(pad) = 404，列表自 y=40 起、底边 392，余 12 px）；行内 64×64 图标（左 8、名字左移 84）；新增来源标签 `SD`/`内置`/`legacy`；**右上角加“商店”按钮**（删除按钮右边缘 `-2`、宽 108，商店放 `-128`，保留 18 px 间距），点击 `PageManager_Load(&Page_Store)`；安装/卸载仍保持“点一次选中、再点一次执行”的两段语义（避免误触，见文件头注释） |
| **新增** `main/middleware/miniapp/miniapp_icon.h/.c` | jpg 解码（复用 `esp_new_jpeg`）→ RGB565 → `lv_image_dsc_t`；输入上限 64 KB，按 64×64 **等比缩放居中**（不拉伸）；解码失败回退“首字母方块+固定色”；LRU 8 张（≈64 KB PSRAM），滚动换入换出 |
| **新增** `main/ui/page_store.c/.h` | 见 4.2 行：独立页 + 列表 + 安装/进度/续装；`destroy` 里停轮询定时器、释放图标缓存 |

> 导航事实：`page_manager.h` 是栈式导航（`Page_t{create,destroy,name}` + `PageManager_Load/Back/BackToMain`，`PAGE_STACK_MAX 8`），`page_miniapp` 已经是这么被 `tab_apps` 压栈的（`tab_apps.c:257`），`page_store` 用同一套，不需要新导航框架。

---

## 5. 分阶段实施与验收

### P1 — 管理与分发（约 8–10 人日）

任务顺序（每步可独立回滚）：

1. 存储根扩展（4.1）：SD 直接列/启动；写目标 auto 策略；上限分层。
2. 图标 + 来源标签（4.5）。
3. 生态目录与断点续装（4.2，**不含 UI**，先跑 API）。
4. 独立 `page_store` UI（`tab_apps` 右上“商店”入口 → 列表 + 安装 + 进度 + 续装）。

**验收（真机，curl）**

```bash
# 1) SD 就地跑：不放 littlefs，直接卡上目录
curl "http://<ip>/api/apps/list"            # 期望出现 "on_sd":true 的条目
curl -X POST "http://<ip>/api/apps/launch?id=fruit_slice"          # 期望 current==fruit_slice
# 2) 生态目录
curl -X POST "http://<ip>/api/apps/catalog/refresh"       # 期望 total≈27
curl "http://<ip>/api/apps/catalog" | head -c 400          # id/name/size/icon
# 3) 断点续装（核心）
curl -X POST "http://<ip>/api/apps/store_install" -d '{"id":"fruit_slice","target":"sd"}'
# 装到第 N 个文件时强行断电/取消 → 重来：
#   期望日志 "resume: skip <done> files"，且只下载剩余文件；最终 {"ok":true}
# 4) 删除语义
curl -X POST "http://<ip>/api/apps/remove" -d '{"id":"dino"}'      # 内置 → readonly_app
```

**P1 不做**：claw 模式运行时（生态包此时仍会被 `unsupported_module` 拒装；这是**预期**，不是 bug）。

### P2 — 运行时最小闭环（约 15–20 人日）

顺序：`display` 骨架（rect/circle/line/arc/text 映射）→ DFN1 字体 → `blit` + arena → `delay` + 双模式 → `storage/json/system` → 包内 `require`/`loadfile`/`io` 沙箱 → 触摸 → `fill_triangle`/`stroke_*` → 图标无关。

**验收**

```bash
# 1) 语法与模块门禁
curl -X POST "http://<ip>/api/apps/install" -d '{"id":"snake","base_url":"https://skills-lab.esp-claw.com/raw/apps/snake","size":18000,"target":"sd"}'
# 期望 ok:true（不再是 unsupported_module:display）
# 2) 首帧 + 运行
curl -o shot.jpg "http://<ip>/api/display/shot"     # 非黑、全屏
curl "http://<ip>/api/apps/list"                    # current==snake，mode=claw
# 3) fruit_slice 完整验收
#    a. 全屏 800×480、无左右黑边
#    b. 触摸 1:1（点哪切哪）
#    c. 30 帧量级：串口 "[fruit_slice] perf fps=..." 报数（args.profile=true）
#    d. 退出：右下角返回/暂停按钮，或 SET 长按 3 s
# 4) 回归：legacy 应用（counter/demo_clock）必须仍走 on_tick 模式且能跑
```

**性能门槛**：`fruit_slice` 平均帧 ≤ 40 ms、`present` 不阻塞 > 10 ms、无 `lv_*` 跨线程调用告警。

### P3 — 按需

`audio` 真实现（`open_output/player` 映射到 `esp_audio_simple_player` 或现有 mixer）、`imu`、`image` 的 `cover/crop`、sha256、版本回滚、per-app storage 配额、legacy 目录清理、`lvgl` 模块（继续挂起）。

---

## 6. 内存与性能预算

| 项 | 预算 | 说明 |
|---|---|---|
| Lua 堆（claw 模式） | **512 KB PSRAM**（legacy 仍 256 KB） | `fruit_slice` 把全部 `.spr` 解包进 Lua 字符串，256 KB 可能不够 |
| 场景图元 | 256 个（每项 ~48 B） | 12 KB PSRAM |
| frame arena（blit 拷贝） | **1.5 MB PSRAM 起**，按需到 4 MB | 每帧 12 个 70×70 精灵 ≈ 118 KB；arena 只增不清，按帧 reset |
| DFN 字体 | 6 档 × ≤64 KB ≈ 384 KB | 常驻 PSRAM；可按会话释放 |
| 图标缓存 | LRU **8 张 × 64×64×2 = 64 KB**（满页 16 张全缓存 128 KB，不这么做） | PSRAM；滚动换入换出，`page_store` 与 `tab_apps` 共用同一实例 |
| 任务栈 | 8 KB 内部（不变） | 沙箱 io/dofile 会增加栈深，**必须**实测 high-water |
| CPU | `present` 只在有脏区时 invalidate | 沿用现有 `take_dirty` |
| 下载 | 单文件一条 HTTPS，4 次退避 | 56 文件约 13 分钟；UI 必须可暂停/续 |

**必须实测的两个数**：`uxTaskGetStackHighWaterMark(miniapp_task)` 在 fruit_slice 运行 60 s 后 ≥ 1.5 KB 余量；PSRAM 峰值 < 8 MB。

---

## 7. 测试矩阵

| 用例 | 期望 |
|---|---|
| SD 拔卡后启动 | 列表仍显示 internal/ROM 应用；SD 应用标灰“卡未挂载”，不崩 |
| SD 包缺 `launcher.json` | 跳过该目录、其他不受影响（沿用 S16） |
| 同名 id 三种根并存 | DATA 生效；删除 DATA 后 SD 接管；ROM 始终只读 |
| 安装中断（取消/断电） | 已下载文件保留；重装只补剩余；`staging` 不产生半包可见 |
| 生态包缺 `display` 依赖（lvgl 系） | 安装期 `unsupported_module:lvgl`，**不落盘** |
| `fruit_slice` 运行 | 全屏、触摸 1:1、帧 ≤40 ms、退出干净（无 `lua_State` 泄漏） |
| legacy 包（counter） | 仍 `on_tick` 模式，按键/触摸不回归 |
| 同一 VM 反复开关 10 次 | 内部堆不下降（无 userdata/font 泄漏） |
| 商店页进出 10 次（称 APPS→商店→Back） | 无定时器/图标 dsc 泄漏；`PageManager_GetCurrent()` 回到 APPS；栈深不超过 `PAGE_STACK_MAX` |
| 图标 jpg 损坏 / 缺 `icon.jpg` | 回退首字母方块，列表不崩、不影响启动 |
| 商店页断网 | 显示缓存目录 + “刷新失败”提示，安装按钮置灰，不弹错误弹窗 |

---

## 8. 风险登记

| # | 风险 | 触发点 | 处置 |
|---|---|---|---|
| R1 | LVGL 9.6 的 `lv_draw_triangle` 接受任意三点，但 SW 光栅实现对斜边方向有约束，可能出现空心/错位 | `fill_triangle` | 先按 `lv_draw_triangle_dsc_t` 直画，帧内自检（面积差）；不正常时退化为扫描线矩形（≤64 条），验收看“扬声器锥形” |
| R2 | `blit` 每帧拷贝量过大 | 多精灵/大图 | arena 上限 + 超限跳帧并 warn；先保证 fruit（118 KB/帧） |
| R3 | DFN 字体在 60/84 号时内存/速度 | 首页标题 | 只缓存实际用到的档位；84 号可回退现有字体 |
| R4 | 8 KB 内部栈被沙箱加深爆栈 | 深递归/大 io | 打开 `CONFIG_FREERTOS_USE_TRACE` 下实测 high-water；必要时 10 KB（先确认内部 largest） |
| R5 | 触摸环形缓冲溢出（claw 应用 33 ms 才读一次） | 快速滑动 | 扩到 32 点 + 覆盖最旧；`screen:touch()` 返回 `count` 供应用判断 |
| R6 | SD 就地跑与“备份/恢复”语义冲突 | 换卡 | 备份只覆盖 internal；SD 应用重新插卡即恢复 |
| R7 | 生态包版本漂移（`_metadata.json` 变化） | 续传 | 用 `last_modified`（没有则用 `_metadata` 的 md5）作 staging key，变了就清空重装 |
| R8 | 下载期间 LVGL 卡顿 | 大包 | 下载在 `miniapp_task`（非 UI 线程）+ 1 MB 分块写盘；UI 只读进度 |

---

## 9. 已确认的决策（2026-12-09）

1. **商店 UI 落点**：独立页 `main/ui/page_store.c`（`PageManager_Load(&Page_Store)` 进入，`Back` 返回 APPS），不做 `tab_apps` 二级视图。
2. **图标规格**：统一 64×64（`tab_apps` 行高 64→72；`page_store` 行同规格；LRU 8 张 ≈ 64 KB PSRAM）。

> 其余按本文件执行；编译与烧录仍按项目约定由你手动执行，我只给代码与验证命令。

---

## 10. 收尾验收记录（2026-12-17）

- **云端生成链路**：AstrBot 一句话 → `pet_miniapp_build` → `/apps/deploy` → 设备
  `miniapp_apps_install`；`rps`（石头剪刀布）、`guessnum`（猜数字）、`whackamole`（打地鼠）
  均实现安装、自动启动、触摸交互与 MODE 退出。
- **应用封面**：插件自动生成 64×64 `assets/icon.jpg` 并写入 `launcher.json.icon`；
  APPS 列表实测显示“石”“猜”等主题封面，不再回落 `LUA` 占位。
- **APPS 列表刷新**：`miniapp_store.c::commit_root()` 提交后 `mi_store_notify_changed()`，
  退出应用后新应用 1 s 内自动出现在 APPS 列表，无需切换 tab。
- **运行时加固**：miniapp 任务栈统一 12 KB（R4 风险由 8 KB 上调为 12 KB）；
  `screen.*` 绑定对浮点坐标四舍五入容错；复杂 Lua 解析不再触发栈保护重启。
- **遗留（不阻塞）**：
  - `whackamole` 每帧重画全屏背景导致 FPS ~12 / CPU 100%，提示词已引导只画变化元素；
  - 历史包 `timer` / `catchcandy`（旧版无封面）需重生成才会带封面。
