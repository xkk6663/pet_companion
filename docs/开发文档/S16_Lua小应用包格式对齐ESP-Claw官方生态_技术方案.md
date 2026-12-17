# S16 Lua 小应用包格式对齐 ESP-Claw 官方生态 — 技术方案

> 状态：**已实施（设备端 + 云端 + 线上部署）** 2026-12-01
> 实施清单、验证结果与真机烧录步骤见 **附录 E**；边界与待决策项见附录 D（其中 1–3 已拍板）。
> 范围：设备端（`main/middleware/miniapp/`、`main/ui/tab_apps.c`、`main/middleware/net/web_server.c`、`main/middleware/ai/ai_miniapp.c`）
> 与云端（`cloud/gateway/ws_gateway.py`、`cloud/astrbot_plugin_pet_miniapp/`、`cloud/skills/pet-miniapp-lua/`）。
> 对照对象：`espressif/esp-claw`（master）与 `espressif/esp-claw-skills-lab`（master）的 App 包契约。
> 本文只给设计与实施路径；具体代码改动按 P0/P1/P2 分批落地。

---

## 0. 结论摘要（先看这五条）

1. **问题定性**：现在的"格式不对"不是字段命名小毛病，而是**包模型缺失**——我们把"一个小应用 = 一个 `.lua` 文件 + 网关旁路的 name/version 参数"当成了契约，官方生态是"**一个小应用 = 一个目录包（launcher.json + scripts/ + assets/）**"。两者无法互相安装，也长不出资源、图标、多脚本、参数。
2. **对齐目标应是"包契约 + 发布/安装协议"，不是"官方运行时"**。设备侧继续用我们自己的 `screen/input/touch/sound + on_tick(20ms)`（这是已验证的、性能可控的模型）；官方那套 `lua_run_script_async + lvgl/storage/thread/capability` 模块体系不在本次范围内，硬搬会把已经跑通的链路推倒重来。
3. **推荐方案 B（目录包 + 清单对齐 + 运行时不动）**：设备 App 根改为 `/littlefs/apps/<app_id>/`，清单改为官方 `launcher.json`（schema_version=1），云端发布改为"目录包 + `_metadata.json` 文件清单"，安装改为"staging 逐文件下载 → 校验 → 原子 rename → publish → 启动"。
4. **生成侧先保持"模型只产一个 main.lua"**：云端发布器自动补 `launcher.json`（`scripts/main.lua` 作为 entry）。这样格式立刻统一，但**不牺牲当前"一句话生成"的成功率**；多文件、图标、args 作为 P1 才向模型开放。
5. **必须先对齐部署基线**：线上 `/opt/pet_gateway/ws_gateway.py` 与仓库内文件 MD5 一致（`b1d2942a…`），但线上 `astrbot_plugin_pet_miniapp/main.py` 是 20804 B，仓库内是 23051 B，**两者不是同一版本**；改造前先确认以哪份为准，否则改完会出现"网关认新协议、插件发旧参数"。

---

## 1. 调研范围与证据

### 1.1 官方（可直接引用的契约）

| 证据 | 位置 | 关键结论 |
|---|---|---|
| App 包规范 | `espressif/esp-claw` → `components/claw_capabilities/cap_app_mgr/skills/app_creator/references/app-package-spec.md` | 目录布局、`launcher.json` 全部字段与校验规则、发布顺序、SYSTEM/DATA 双根与 shadow 语义 |
| 注册表实现 | `components/common/app_registry/src/app_registry.c` | 清单 4 KB 上限、cJSON 严格解析、entry 必须存在、icon 缺失回退、id 与目录名必须一致、publish=校验+reload+通知、remove 只删 runtime 根 |
| App 管理工具 | `components/claw_capabilities/cap_app_mgr/src/cap_app_mgr.c` | `publish_app` / `remove_app` 两个能力，错误码 `app_not_found / invalid_app / busy / readonly_app` |
| 官方商店安装器 | `application/edge_agent/fatfs_image/system/apps/app_store/scripts/store_worker.lua` | **官方也是逐文件下载**：读 `_metadata.json` 的 `files` 数组 → 下到 `cache/app_store/staging` → 校验 launcher → `rename` 到 `apps/<id>` → `publish_app`；失败清理 staging；文件数 ≤512、必须含 `launcher.json`、空间检查 `size+64KB`、图标 ≤64KB |
| 官方商店清单 | `functions/raw/apps-data.json` + `/raw/apps/<id>/_metadata.json` | 目录项 `{id,title,name,description,metadata:{category,peripherals},totalSize,icon}`；包清单 `{kind:"app", name:id, files:[相对路径…]}` |
| 运行时数据目录 | https://esp-claw.com/zh-cn/reference-project/ | `apps/<app_id>/{launcher.json, scripts/, assets/}`；`skills/<skill_id>/SKILL.md + scripts/`；两者是**独立命名空间** |
| 多脚本与 args | `components/common/lua_module_builder/skills/lua_package_authoring/SKILL.md` | 运行脚本目录被前置进 `package.path`，包内模块可 `require("module_name")`；清单 `args` 作为全局 `args` 对象注入 |
| 商店里的真实包 | `espressif/esp-claw-skills-lab` → `apps/snake|dino|clock_dial_demo/launcher.json` | 生态实际使用的 `catalog` 扩展字段：`description / author / simulator / category / tags / peripherals / description_i18n`，图标 `assets/icon.jpg` |

### 1.2 本设备端现状（已核对源码）

| 项 | 现状 | 出处 |
|---|---|---|
| 仓库根 | `/littlefs/miniapp/<id>/app.lua`（+ `app.lua.bak` + `manifest.json`），兼容 M1 平铺 `<id>.lua` | `miniapp_store.h` 头注释、`miniapp_store.c` |
| 清单 | 自造 5 字段：`{id,version,name,hash,size}`，无 schema 版本，极简 `strstr` 解析 | `mi_store_save()`、`json_str()` |
| 入口 | 固定 `app.lua`，不可指向子目录 | `app_lua()` |
| 单文件上限 | 64 KB（`MI_APP_MAX_BYTES`），应用数上限 64 | `miniapp_store.h` |
| 安装 | 单 URL 下载 → 校验 `size` + 32 位小写 MD5 → 候选 VM 编译 → 首帧屏障 → 落盘 → 压页 | `miniapp_runtime.c:839 do_install()`、`miniapp_runtime_install()` |
| 发布 | 网关 `POST /miniapp/publish|deploy` 落盘 `static/miniapps/<id>-<ver>.lua`，返回单文件 `url/size/hash` | `ws_gateway.py` §小应用 |
| 生成 | 插件工具参数只有 `name/code/id/version`；`code` 是一整段 Lua 字符串 | `astrbot_plugin_pet_miniapp/main.py` `TOOL_ARGS` |
| SD | 导入源 `/sdcard/miniapps/*.lua`，备份 `/sdcard/miniapps/backup/<id>.lua`，只补缺失 id | `mi_store_import_from_sd()`、`mi_store_restore_from_sd()` |
| 内置 | `main/miniapps/*.lua` 用 `EMBED_TXTFILES` 单文件打进固件，开机写进同一仓库 | `miniapp_builtin.c` |
| 运行时 | 单 Lua 任务 8 KB 内部栈、Lua 堆 256 KB PSRAM、`on_tick(dt=20ms)`、图元 128 / 文本 40 / 单条 127 B | `miniapp_runtime.c`、`S13` |
| 键位回调签名 | `dispatch_button_click()` 给 `on_button_click(name)` 传 **字符串** `"set"/"mode"/…`，而 `S12` 文档写的是 `(k,e)` | `miniapp_runtime.c:930` vs `S12` §1 |

### 1.3 云端现状（含线上）

| 项 | 现状 |
|---|---|
| 服务器 | `root@120.76.230.17`（`iZwz9hwmu1p2y9wlfsdw7jZ`，Ubuntu），网关 systemd `pet-gateway`，AstrBot 容器 `/opt/astrbot` |
| 网关 | `/opt/pet_gateway/ws_gateway.py` 79189 B，MD5 `b1d2942a4789bc3c4b0122a96bff524f`，与仓库内文件**完全一致** |
| 静态发布区 | `/opt/pet_gateway/static/miniapps/` 现存 5 个平铺文件：`cloud_catch-1.lua`、`cloud_whack-1.lua`、`counter-v1.lua`、`demo_clock-1.lua`、`test_pipe-v1.lua`，合计 24 KB |
| 插件 | `/opt/astrbot/data/plugins/astrbot_plugin_pet_miniapp/main.py` 20804 B（线上），仓库版 23051 B —— **版本不一致** |
| 网关日志 | `2026-11-30 01:16` 4 次 `miniapp_install` 均 `ok:true`，设备侧 `runtime` 正常，说明当前协议在跑，但只传单文件 |
| 静态路由 | `app.mount("/static", StaticFiles(directory=static_dir))`，**天然支持子目录**，改成 `/static/apps/<id>/…` 不需要新增路由 |

---

## 2. 官方 App 包契约（逐条核对后的准确版）

### 2.1 布局

```text
apps/
└── app_id/
    ├── launcher.json      # 必需
    ├── scripts/           # 必需（至少含 entry 指向的 .lua）
    │   └── main.lua
    └── assets/            # 可选
        └── icon.jpg
```

- `launcher.json` 与它引用的 entry 脚本**必需**；包内文件归本 App 所有，**不得引用其他 App / Skill 的文件**。
- 固件自带 App 在**只读 SYSTEM 根**；运行时安装的 App 在**可写 DATA 根**；同 id 时 **DATA 覆盖 SYSTEM**，删掉 DATA 覆盖后 SYSTEM 重新可见。
- App 与 Skill **命名空间与生命周期独立**（所以我们的 `miniapp` 概念应对齐 `apps`，而不是 `skills`）。

### 2.2 `launcher.json` 字段（官方实现里真正会校验的）

| 字段 | 必需 | 类型/约束 | 缺省 | 校验代码 |
|---|---|---|---|---|
| `schema_version` | 是 | 必须整数 `1` | — | `app_registry.c` parse_manifest |
| `id` | 是 | 1–63，`[A-Za-z0-9_-]`，**必须等于目录名** | — | 同上 |
| `entry` | 是 | 包内相对路径、`.lua` 结尾、**文件必须存在**、不得绝对/含 `..`/含 `\` | — | 同上 |
| `icon` | 否 | 包内相对路径、`.jpg`/`.jpeg`；文件缺失时**回退默认图标**不报错 | 无 | 同上 |
| `display_name` | 否 | 非空字符串 | `id` | 同上 |
| `args` | 否 | 必须是 **object** | `{}` | 同上，转成 JSON 文本注入全局 `args` |
| `order` | 否 | 必须是整数 | `0` | 同上 |
| `visible` | 否 | 必须是布尔 | `true` | 同上 |
| 未知字段 | — | **忽略**（用于前向兼容，不得随意删） | — | 规范原文 |

- 清单编码后 **≤4096 B**；非法包只记日志并跳过，不影响其他 App。
- 发布顺序：**先写所有支撑文件，最后写 `launcher.json`**，避免半装包被当成完整 App。
- 发布（`publish_app`）= 校验清单 + 重载注册表 + 通知监听者；**不补依赖、不注入缺失的 Lua 模块**。
- 删除只删 DATA 根；对 SYSTEM App 返回 `readonly_app`。

### 2.3 官方商店的安装协议（这是我们要对齐的"发布侧"）

`store_worker.lua` 的真实流程：

1. `GET /raw/apps-data.json` 取目录（含 `id/title/description/metadata/totalSize/icon`）。
2. `GET /raw/apps/<id>/_metadata.json` → `{kind:"app", name:<id>, files:[...]}`，要求 `#files ∈ [1,512]` 且必须包含 `launcher.json`；路径逐条判空、不以 `/` 开头、不含 `\\`/`:`/控制字符/`//`/`.`/`..`。
3. 检查空闲空间 > `size + 64 KB`。
4. 清空 `staging` → 逐文件 `GET` 到 `staging/<path>`（自动建父目录）。
5. 读回 `staging/launcher.json` 再校验：`schema_version==1`、`id` 与目录名一致、`entry` 以 `.lua` 结尾且**在 files 列表里**、`icon` 若声明也必须在 files 列表里。
6. `rename(staging → apps/<id>)` **原子切换**，然后 `publish_app({app_id})`。
7. 任一步失败 → 清理 staging（只清理自己拥有的目录）。

**关键判断**：官方自己都不做"单文件整包下载"，而是**清单 + 逐文件 + staging + rename + publish**。我们的"单 URL 单 Lua"其实比官方更原始；改成目录包不需要发明新协议，照它的形状做即可。

---

## 3. 差异对照表（"格式不对"到底差在哪）

| # | 维度 | 本设备现状 | 官方生态 | 后果 |
|---|---|---|---|---|
| 1 | 包单位 | 一个 `.lua` 文件 | 一个**目录包** | 无法带脚本以外的任何东西 |
| 2 | 目录名 | `/littlefs/miniapp/` | `apps/` | 从 skills-lab 下的包不能直接用；我们的包也不能丢进官方模拟器/商店 |
| 3 | 清单文件 | `manifest.json`（自造 5 字段） | `launcher.json`（schema_version=1） | 语义、校验、默认值全不对齐，外部工具无法识别 |
| 4 | 入口 | 固定 `app.lua` | `entry` 指向 `scripts/*.lua` | 不能多脚本、不能换入口 |
| 5 | 多脚本 | 无（`require` 已禁用） | `scripts/` 多文件 + `package.path` 前置 | 复杂应用只能塞一个文件，8 KB 建议上限被迅速撑爆 |
| 6 | 元数据归属 | 网关参数 `name/version` 覆盖清单 | 清单自带 `display_name/id/order/visible/args` | 同一事实存两处，云端与设备会漂移（APPS 显示名就是网关传的） |
| 7 | 图标 | 无 | `assets/icon.jpg`，列表回退默认 | APPS 页只能是纯文字行 |
| 8 | 参数 | 无 | `args` 对象 → 全局 `args` | 一份代码无法复用到不同主题/关卡 |
| 9 | 版本 | `manifest.json.version` + 文件名 `<id>-<ver>.lua` | 官方清单**没有** version（商店用 `totalSize`/目录项） | 版本是我们私有概念，且覆盖后不可回滚 |
| 10 | 发布粒度 | 单文件 URL | 包目录 + `_metadata.json` files 列表 | 无法增量/多文件；一次发布只能一个文件 |
| 11 | 完整性校验 | 整文件 `size + MD5` | 商店只校验"文件存在 + HTTP 200" | 我们是"更严"的，但不能按文件校验 |
| 12 | 安装原子性 | 单文件 `.tmp→rename` + `.bak` | staging 目录 → 整目录 rename | 多文件场景下单文件原子不够 |
| 13 | 可见性/排序 | 无 | `visible` / `order` | 内置探针类应用无法隐藏；列表顺序不可控 |
| 14 | ID 规则 | 仅小写 `[a-z0-9_-]`，首字符不能 `-`/`_` | `[A-Za-z0-9_-]`，1–63 | 外部包 id 含大写会被我们拒 |
| 15 | 清单上限 | 未限（512B 读缓冲） | 4096 B | 清单稍微长一点就解析失败 |
| 16 | 只读/可写分离 | 单根，内置与用户应用混放 | SYSTEM（只读）/ DATA（可写）双根 + shadow | 内置应用可被删除；升级固件可能被覆盖 |
| 17 | 生命周期 | `on_start/on_tick` 自定义 | 官方 app 为 `lua_run_script_async` + 模块体系 | 生态包里的 `lvgl/storage/json/thread` 我们**跑不了** |
| 18 | 键位回调 | `on_button_click("set")` 字符串 | 不适用（官方是按键模块） | 我们自己的文档与实现不一致，生成模型两边都对不上 |

> 第 17、18 条要单独说清：**包格式能对齐 ≠ 运行时能对齐**。生态包的一大半依赖官方模块（`lvgl`、`storage`、`json`、`thread`、`capability`、`http_request`），我们只有 `screen/input/touch/sound/app`。对齐后我们获得的是"**结构与协议互通**"，不是"生态应用即插即跑"。这一点必须写进文档和云端提示词，避免用户装了个官方包发现黑屏。

---

## 4. 方案选择（三条路，选 B）

| 方案 | 做法 | 优点 | 代价/风险 | 结论 |
|---|---|---|---|---|
| A | 只改字段名：`manifest.json` → `launcher.json`，其余不动 | 改动最小（1 天） | 仍是单文件，资源/多脚本/图标/args 全无；与官方目录布局不兼容 | 不采纳（治标） |
| **B** | **目录包 + 官方 `launcher.json` + 文件清单协议；运行时 API 不动** | 与官方包结构、商店安装流程同构；保留已验证的 `on_tick` 运行时；可分阶段 | 设备/网关/插件三处都要改；双格式并存期 | **推荐** |
| C | 全量照搬官方 App 运行时（`lua_run_script_async` + 官方模块 + 事件总线） | 生态应用可直接跑 | 等于重写已跑通的显示/触摸/音频/首帧屏障链路，内存与栈模型全部要重估 | 不采纳（超出收益） |

**B 的核心取舍**：
- 对齐**磁盘布局 + 清单 schema + 发布清单 + 安装流程**（这四样是"管理/拓展"的痛点）。
- 不对齐**Lua 模块体系与调度模型**（这是性能与稳定性资产）。
- 用**扩展字段**承载我们独有的东西（`version`、`catalog`、`file_meta` 校验），利用官方"未知字段忽略"的前向兼容规则，做到**双向可装**：
  - 我们发的包 → 官方 `app_store` 能装（它只要求 `files` 是字符串数组且含 `launcher.json`）；
  - 官方包 → 我们能装（没有 `file_meta` 时退化为总大小校验）。

---

## 5. 目标格式（v2 包规范，建议直接作为冻结版本）

### 5.1 设备侧目录

```text
/littlefs/
├── apps/                        # DATA App root（可写，运行时安装）
│   ├── <app_id>/
│   │   ├── launcher.json        # schema_version=1，官方字段 + 扩展
│   │   ├── scripts/
│   │   │   ├── main.lua         # entry（P0 固定这一个）
│   │   │   └── <module>.lua     # P1：包内 require
│   │   ├── assets/
│   │   │   └── icon.jpg         # P1
│   │   └── data/                # P2：storage.get/set 落盘（每 app ≤4 KB）
│   └── .trash/                  # 卸载/回滚暂存（不参与扫描）
├── apps_rom/                    # SYSTEM App root（只读约定，P1）
│   └── <builtin_id>/…           # 内置应用；与 apps/ 同 id 时 apps/ 覆盖
└── miniapp/                     # legacy，只读兼容（P0 读、P2 移除）
    ├── <id>/app.lua + manifest.json
    └── <id>.lua                 # M1 平铺
```

- **为什么改叫 `apps`**：官方生态、商店、文档、模拟器全都用 `apps/`；保留 `miniapp` 会让"从生态拿包"永远要一次额外转换。改名成本集中在 `MI_STORE_ROOT` + 扫描/备份路径，一次性。
- **只读根的现实约束**：littlefs 不支持 POSIX 权限，"只读"只能靠**路径约定 + 代码不写**。P0 先单根（内置也装 `apps/`，清单加 `"builtin": true`，删除入口拦截）；P1 再拆 `apps_rom/`；真正的 shadow 语义按官方规则实现（`apps/<id>` 覆盖 `apps_rom/<id>`）。

### 5.2 `launcher.json`（我们发出去的包）

```json
{
  "schema_version": 1,
  "id": "pomodoro",
  "display_name": "番茄钟",
  "version": "v1",
  "entry": "scripts/main.lua",
  "icon": "assets/icon.jpg",
  "args": { "theme": "dark", "minutes": 25 },
  "order": 20,
  "visible": true,
  "builtin": false,
  "requires": ["screen", "touch", "input", "sound"],
  "catalog": {
    "description": "25 分钟专注、5 分钟休息，SET 暂停、MODE 退出。",
    "description_i18n": { "zh-cn": "25 分钟专注、5 分钟休息，SET 暂停、MODE 退出。" },
    "author": "pet_companion",
    "category": ["utility", "timer"],
    "tags": ["pomodoro", "timer"],
    "peripherals": ["display", "speaker", "button"]
  }
}
```

字段策略：

| 字段 | 归属 | 说明 |
|---|---|---|
| `schema_version/id/display_name/entry/icon/args/order/visible` | 官方 | 严格照官方类型与校验，**不自造同义字段** |
| `version` | 扩展 | 官方无此字段、会忽略；我们用于 APPS 显示、云端回滚、deploy 比对 |
| `builtin` | 扩展 | 内置应用标记，UI 层禁止删除（替代 SYSTEM 根的过渡手段） |
| `requires` | 扩展 | 能力声明。P1 用于"装之前先判能不能跑"，避免装完黑屏（生态包常见 `lvgl/storage/json`） |
| `catalog` | 生态扩展 | 与 skills-lab 完全同名同义，未来接商店/目录页直接可用 |

**ID 策略（要保持一致，否则云端与设备目录会错位）**：
- 设备侧放宽到官方正则 `[A-Za-z0-9_-]{1,63}`（为了能装生态包），但 **云端生成/发布时强制小写归一化**（LittleFS 与 URL 都大小写敏感，大小写混用会让 `auto_id` 与目录名对不上）。
- 目录名必须等于 `launcher.json.id`，这是官方硬校验，也是我们扫描时的主要一致性检查。

### 5.3 包清单 `_metadata.json`（发布侧，官方兼容 + 我们的校验扩展）

```json
{
  "kind": "app",
  "name": "pomodoro",
  "version": "v1",
  "schema_version": 1,
  "total_size": 8123,
  "entry": "scripts/main.lua",
  "files": ["launcher.json", "scripts/main.lua", "assets/icon.jpg"],
  "file_meta": {
    "launcher.json":   { "size": 612,  "md5": "…" },
    "scripts/main.lua":{ "size": 7050, "md5": "…" },
    "assets/icon.jpg": { "size": 461,  "md5": "…" }
  },
  "requires": ["screen", "touch", "input", "sound"]
}
```

- `files` 保持**字符串数组**（官方商店只认这个形状，≤512；我们收紧到 ≤16）。
- `file_meta` 是我们扩展：官方装我们的包时忽略它；我们装官方包时它不存在，退化为 `Content-Length` + 总大小校验。
- `total_size` 与 `entry` 官方商店也会读（`totalSize` 在目录项里），保持同名。

### 5.4 安装流程（设备侧，与官方商店同构）

```
① 取清单   GET <base>/_metadata.json（≤4KB）→ 校验 kind/name/id/files/路径安全
② 空间检查 free > total_size + 64KB
③ staging  /littlefs/apps/.staging/<id>/   （先清空）
④ 逐文件   GET <base>/<path> → 写 staging/<path>，边写边校验 size（+md5 若有 file_meta）
⑤ 清单复检 读回 staging/launcher.json：schema_version==1、id==目录名、entry 在 files、
           entry 以 .lua 结尾、icon 若声明也在 files、args 是 object、order 是整数
⑥ 原子切换 旧 apps/<id> → apps/.trash/<id>-<ts>；staging → apps/<id>
⑦ publish  扫描注册表（重载条目）+ 候选 VM 编译 entry + on_start + 首帧屏障
⑧ 失败回滚 .trash 恢复为 apps/<id>，staging 清理，旧应用与旧 VM 不动
```

要点：
- **先写支撑文件、最后写 `launcher.json`**（官方原文要求）——在 staging 里也遵守，便于"清单存在即完整"的判断。
- 编译失败**不落正式目录**（保留现有"候选 VM 语义"：坏包不进仓库）；因此第 ⑥ 步 rename 应发生在编译通过之后，或 rename 后失败再回滚。推荐：**先在 staging 编译候选 VM → 通过后再 rename**（这样坏包连目录都不会留）。
- 单文件 legacy 安装路径保留为 v1 分支，行为不变。

### 5.5 运行时约定（保持自有 API，只补三件事）

1. **入口从 `app.lua` 改为 `launcher.json.entry` 指向的路径**（P0 仍只有一个脚本，但读取走清单）。
2. **`args` 注入**：`vm_build()` 后把 `args` 解析成 Lua table 设为全局 `args`（与官方语义一致）。P0 可先只支持空对象，P1 开放给生成侧。
3. **修正 `on_button_click` 签名**（这是现存的实打实 bug）：统一为 `on_button_click(k, e)`（`k: 0=SET 1=MODE 2=VOL- 3=VOL+`，`e` 同 `input.pop()` 的语义），或**同时兼容字符串名**（先试 `(k,e)`，若函数报错/参数类型不符再退 `(name)`）。文档、`LUA_SDK`、`SKILL.md` 三处必须同步，否则生成模型会继续按旧文档写出"看起来对、实际签名错"的代码。
4. **多脚本 `require`（P1）**：官方做法是把运行脚本目录前置进 `package.path`。我们目前把 `package/require` 置 nil，P1 需评估：只开放**受限 `require`**（仅允许 `apps/<id>/scripts/*.lua`，禁绝对路径与 `..`），或干脆不做、坚持单文件（更安全）。建议 **P1 默认不做**，等有真实多文件需求再评估——现在应用都在 8 KB 内。

---

## 6. 协议与接口改造

### 6.1 网关（`cloud/gateway/ws_gateway.py`）

| 接口 | 现状 | v2 |
|---|---|---|
| `POST /miniapp/publish` | `{id,version,code}` → 落 `<id>-<ver>.lua` | **保留**（内部包装成 v2 单脚本包，行为对旧插件不变） |
| `POST /apps/publish` | 无 | `{id,version,files:[{path,text|base64}],meta?}` → 落 `static/apps/<id>/`，生成 `_metadata.json`，返回 `{package_url,total_size,entry_md5,files}` |
| `POST /miniapp/deploy` | 下发 `miniapp_install{url,size,hash}` | **保留**（旧固件路径） |
| `POST /apps/deploy` | 无 | 下发 `apps_install{id,base_url,total_size,entry,timeout}` |
| `GET /apps/list` | 无 | 列出已发布包（id/version/total_size/files）便于运维 |
| `GET /static/apps/<id>/…` | 已有（StaticFiles 支持子目录） | 直接可用，无需新路由 |

发布落盘规则：
- `static/apps/<id>/` = **latest**（含 `_metadata.json` 与全部文件）
- `static/apps/.history/<id>/<version>/` = 历史包（用于回滚）
- 发布前把旧 latest 复制进 history（`cp -al` 硬链接即可省空间），再原子替换 `static/apps/<id>`；**禁止半包可见**（先写 `.tmp-<id>` 再 `os.replace`）。
- 校验：id 正则、路径安全（同官方：无前导 `/`、无 `..`、无 `\`、无控制字符、无 `//`）、文件数 ≤16、单文件 ≤64 KB、总 ≤96 KB、必须含 `launcher.json` 且其 `id == 目录 id`、`entry` 在 files 内。
- `public_base` 继续用于拼设备可达 URL（设备在 NAT 后，必须绝对地址）。

### 6.2 设备 MCP 工具（`ai_miniapp.c`）

新增 `self.miniapp.apps_install`（→ 动作名 `apps_install`），参数：

| 参数 | 类型 | 说明 |
|---|---|---|
| `id` | string | 1–63，`[A-Za-z0-9_-]` |
| `base_url` | string | 包根绝对 URL（`http://` 或 `https://`），如 `http://120.76.230.17:8081/static/apps/pomodoro` |
| `total_size` | int | 清单 total_size，用于空间检查 + 上限 |
| `timeout` | int | 可选，默认 25 s |

`miniapp_install`（单文件）**保留**，caps 同时上报两个工具；云端优先用 `apps_install`，旧固件/旧插件仍走 `miniapp_install`。
> 注意：`ai_action.c` 把 MCP 工具名规整成"去 `self.`、点换下划线"，所以设备侧工具名必须是 `self.miniapp.apps_install` 才能在云端看到 `apps_install`。

### 6.3 本地自检端点（`web_server.c`）

| 端点 | 用途 |
|---|---|
| `POST /api/apps/install?id=&version=` + body=`_metadata.json` 同构 JSON（含 base_url） | 不联网包（body 里带 `code` 单文件）时仍走 legacy；带 `base_url` 时走 v2 |
| `POST /api/apps/install_upload` + multipart（P2） | 直接从浏览器/脚本上传整个包（跳过网关，调试最省事） |
| `GET /api/apps/list` | 返回 `id/display_name/version/entry/size/order/visible/legacy`（`/api/miniapp/list` 保留别名） |
| `POST /api/apps/publish?id=` | 校验已落盘包 + 重载注册表（对齐官方 `publish_app` 语义，调试用） |
| `POST /api/apps/remove?id=` | 删除 DATA 包；`builtin` 拒绝 |

---

## 7. 固件改造清单（文件级）

| 文件 | 改动 | 规模 |
|---|---|---|
| `miniapp_store.h` | 根常量改 `/littlefs/apps`（保留 `MI_STORE_ROOT_LEGACY`）；`mi_app_info_t` 增 `display_name/entry/icon/order/visible/builtin`；新增 `mi_store_pkg_*` API | 中 |
| `miniapp_store.c` | `scan` 改读 `launcher.json`（cJSON，替代 `json_str`）；`save` → `pkg_begin/put_file/commit/abort`（staging + 原子 rename）；`load` 按 `entry` 读；`remove` 删整目录并移入 `.trash`；SD 备份改整包目录；legacy 兼容读 | 大（本文件是主战场） |
| `miniapp_runtime.c` | `do_install` 拆成 `install_v1(单文件)` 与 `install_v2(清单+多文件)`；`vm_build` 从 entry 读源码；注入 `args`；修 `dispatch_button_click` 签名 | 中 |
| `miniapp_builtin.c` | 内置表增 `entry/display_name/order`；写包时先写 `scripts/main.lua` 再写 `launcher.json`；`builtin=true` | 小 |
| `miniapp_screen.c` | 不改（与包格式无关） | — |
| `web_server.c` | 新增 `/api/apps/*`；`/api/miniapp/install` 保留为 legacy；`list` 输出新字段 | 中 |
| `ai_miniapp.c` | 新增 `apps_install` 工具与参数校验（base_url 允许 https） | 小 |
| `tab_apps.c` | 列表用 `display_name`；`order` 排序；`visible` 过滤；P1 加 64×64 图标（PSRAM 缓存，失败回退文字） | 小 |
| `CMakeLists.txt`（main） | 内置应用若改多文件，`EMBED_TXTFILES` 增加清单/图标；`REQUIRES` 已含 `cjson`（无需新增） | 小 |
| `page_miniapp.c` | 不改（退出/按键接管逻辑与包无关） | — |

复用已有资产：`cJSON` 已在 `main/CMakeLists.txt` 依赖里（`ai_action.c` 在用），解析清单不需要引新组件；`esp_http_client` 已有；MD5 已有（`md5_matches`）。

---

## 8. 云端改造清单

| 文件 | 改动 |
|---|---|
| `cloud/gateway/ws_gateway.py` | 新增 `/apps/publish`、`/apps/deploy`、`/apps/list`；`_app_publish()` 包校验 + 落盘 + `_metadata.json` 生成；`/miniapp/*` 内部改走包装（对外契约不变）；deploy 支持 `apps_install` |
| `cloud/astrbot_plugin_pet_miniapp/main.py` | 工具参数增 `files`（可选）；**默认仍只收 `code`**，内部组装 `[{path:"scripts/main.lua",text:code}]` 并让网关补 `launcher.json`；`name/version/args` 写进清单；错误码映射增 `bad_manifest/no_entry/too_many_files/pkg_too_large` |
| `cloud/skills/pet-miniapp-lua/SKILL.md` | 增加"包结构"一节（entry/scripts/launcher.json 由云端自动生成，模型不必手写）；保留现有键位/性能/首帧硬规则；**修正 `on_button_click` 签名** |
| `cloud/astrbot_plugin_pet_miniapp/LUA_SDK` | 同上，签名与 API 表以固件为准；增加"生成仍是一段 Lua，不要手写 launcher.json"的说明 |
| 服务器运维 | ①备份 `/opt/pet_gateway/ws_gateway.py` 与 `static/`；②按 §5.1 建 `static/apps/`；③把现有 5 个 `.lua` 包装成 v2 包（见 §9.3）；④`systemctl restart pet-gateway`；⑤插件的 `main.py` 先与仓库对齐再替换 |

> 部署提醒：线上插件与仓库版本已不一致（20804 B vs 23051 B）。**改造前必须先确定基线**，否则会出现"网关按 v2 收包、插件仍发单文件"或反之的错配。

---

## 9. 兼容与迁移

### 9.1 兼容矩阵（P0 必须全绿）

| 输入 | 设备行为 |
|---|---|
| `/littlefs/apps/<id>/launcher.json` + scripts | v2 正常路径 |
| `/littlefs/apps/<id>/` 无 `launcher.json` | 视为损坏包，跳过并记日志（不崩） |
| `/littlefs/miniapp/<id>/app.lua` + `manifest.json` | legacy 读；首次启动/首次扫描时**自动合成 `launcher.json`** 写回（`entry:"scripts/main.lua"`，把 `app.lua` 改名/复制进 `scripts/main.lua`），并标记 `legacy_migrated` |
| `/littlefs/miniapp/<id>.lua`（M1 平铺） | legacy 读；同上迁移，`display_name` 取 id |
| `/sdcard/miniapps/*.lua` | legacy 导入不变；新增 `/sdcard/apps/<id>/` 整包导入 |
| `/sdcard/miniapps/backup/*.lua` | legacy 备份读取；**新备份写 `/sdcard/apps/backup/<id>/`（整目录）**，两处都扫、只补缺失 |
| 云端旧接口 `miniapp_install` | v1 分支，行为与现在完全一致 |

迁移原则：**读旧写新**。旧格式只读不写；一旦某应用被重新安装/启动过迁移，就以 v2 落盘。

### 9.2 上线顺序（避免设备与云端互相等）

1. **设备固件先发**（同时支持 v1/v2 安装与 legacy 读取）→ 烧录验证。
2. **网关加 `/apps/*`**（保留 `/miniapp/*`）→ 用旧插件仍能装 v1，用 curl 可装 v2。
3. **插件切到 v2**（默认单脚本包装）→ 一句话生成走新协议。
4. **迁移存量包**：把线上 5 个 `.lua` 转成 v2 目录包，设备侧重新 deploy 一次或走 SD 导入。

顺序不能反：先改云端而设备还是旧固件，`apps_install` 会被设备当未知动作丢弃。

### 9.3 存量 5 个应用的迁移（具体）

对 `cloud_whack-1`、`cloud_catch-1`、`counter-v1`、`demo_clock-1`、`test_pipe-v1`：

```
static/apps/<id>/
├── launcher.json          # 由脚本按原 name/version 生成（id/display_name/entry/version）
└── scripts/main.lua       # 原 <id>-<ver>.lua 内容原样搬入
```

- `id` 取文件名去 `-<ver>` 前缀部分（`cloud_whack`、`cloud_catch`、`counter`、`demo_clock`、`test_pipe`）。
- `display_name` 用部署时的中文名（`接方块/打地鼠/计数器/时钟/自检`），`version` 保留原值。
- `test_pipe` 标记 `visible:false`（它只是链路自检，不该出现在 APPS 列表）。
- 迁完用 `GET /apps/list` 核对 id/version/entry 与设备 `GET /api/apps/list` 一致。

---

## 10. 资源与性能预算

| 项 | 预算 | 依据/理由 |
|---|---|---|
| Storage 分区 | `0x780000` = 7.5 MB，实体素材约 6.5 MB，**余量约 1 MB** | `partitions.csv` 注释（fonts 2.74 + models 3.49 + icons 0.14） |
| App 总配额 | **≤512 KB**（含内置） | 留 500 KB 给字体/模型/截图/日志 |
| 单包 | **≤96 KB** | 官方商店单包普遍 <60 KB（dino 23 KB + icon 2 KB） |
| 单文件 | **≤64 KB**（沿用 `MI_APP_MAX_BYTES`） | 与云端 publish 上限一致，避免两套限制 |
| 文件数 | **≤16**（官方允许 512，我们按 MCU 收紧） | 16 次 HTTP ≈ 3–6 s（明文，公网），可接受 |
| 图标 | **≤48 KB**（jpg），列表 64×64 缩放 | 解码成本在 PSRAM，按需缓存 1 张/页 |
| 清单 | **≤4096 B**（对齐官方） | 官方硬上限，超了直接判非法 |
| 安装超时 | 设备 25 s、网关 75 s | 现在 15 s/60 s 对 16 文件偏紧 |
| 运行时 | 不变：8 KB 内部栈、256 KB PSRAM Lua 堆、20 ms tick | S13 实测稳态 |

> 建议加一道**开机自检**：扫描 `apps/` 时统计总字节，超 512 KB 记 warn（不拒绝启动），给运维留出清理依据。

---

## 11. 安全设计

| 风险 | 处置 |
|---|---|
| 路径穿越（`../`、绝对路径、`\`、`//`、控制字符） | 与官方同一套校验，**逐条 files 检查**；`staging` 目录必须在 `apps/.staging/` 下 |
| 清单撒谎（`entry` 指向不存在/包外文件） | 复检阶段强制 `entry ∈ files` 且存在；`icon` 同理 |
| 包内文件数/大小爆炸（zip bomb 类） | 文件数 ≤16、单文件 ≤64 KB、总 ≤96 KB、清单 ≤4 KB；下载前先 `total_size` 预检 |
| id 与目录不一致 | `launcher.json.id` 必须等于目录名；扫描时不一致直接跳过 |
| 半装包被当成完整 App | staging + 最后写 `launcher.json` + 整目录 rename |
| 坏包覆盖好包 | 候选 VM 编译通过后才 rename；失败保留旧包与旧 VM |
| 未知/非法字段 | 按官方"未知字段忽略、非法清单跳过"处理，绝不因一个坏包阻塞整个列表 |
| 后续完整性升级 | P2：`_metadata.json` 增 `sha256`，发布侧与设备侧双算；先保留 MD5 兼容 |

---

## 12. 风险与取舍（写清楚，避免"对齐"变"照搬"）

1. **运行时不兼容是硬边界**：生态包常用的 `lvgl/storage/json/thread/http_request/capability` 我们没有。对齐后建议在 APPS 列表/安装前用 `requires` 做一次能力比对，缺能力直接提示"此应用需要 XX，本设备不支持"，**而不是装完黑屏**。
2. **`args` 与多脚本会增加生成复杂度**：P0 坚持"模型只产 `scripts/main.lua`"，`launcher.json` 由云端生成；否则模型要同时写清单和代码，成功率会掉（现在 `code ≤8 KB` 的一次成功区间是实测出来的）。
3. **图标是纯收益但要控成本**：jpg 解码到 64×64 需要 PSRAM 缓冲；列表一次只解当前页的可见项，失败回退默认图标（官方语义）。
4. **双格式并存期必须有时限**：建议 legacy 读取保留到 P2，`miniapp/` 目录在 P2 做一次"迁移+删除"，避免两套路径长期维护。
5. **manifest 只有 4 KB**：`catalog.description` 别写长文，i18n 只留一行中文；超限会让整个 App 非法（官方行为）。
6. **改名 `miniapp`→`apps` 是一次破坏性变更**：`sdkconfig`/脚本/文档里的路径都要同步；`/api/miniapp/*` 端点保留别名至少一个版本，避免调试脚本全废。
7. **littlefs 不支持权限**：SYSTEM 只读靠约定，`builtin` 标记 + 删除入口拦截是过渡期唯一可靠手段。

---

## 13. 分阶段实施计划与验收

### P0（1–2 天，格式落地，能力不扩）

- 设备：`/littlefs/apps` + `launcher.json` 读取 + v2 单脚本安装（清单+1 文件）+ legacy 读取/迁移 + `/api/apps/list`。
- 云端：`/apps/publish|deploy` + 存量 5 包迁移；插件内部包装（对外仍收 `code`）。
- 验收：
  1. `curl POST /apps/publish`（id=`p0demo`, files=[scripts/main.lua]）→ 返回 `package_url`，`GET <package_url>/_metadata.json` 含 `launcher.json` 与 `entry`；
  2. `POST /apps/deploy` → 设备 `GET /api/apps/list` 出现 `p0demo`，`current=="p0demo"`，截图非黑；
  3. 旧路径 `POST /miniapp/install`（body=Lua）仍能装、能跑（v1 分支不回退）；
  4. 重启后 `apps/p0demo/` 仍在，可离线启动；
  5. 手动删 `launcher.json` → 列表跳过该包，其他应用不受影响（不崩）。

### P1（2–3 天，能力扩展）

- 多文件包（`scripts/` 多脚本，默认仍单脚本）、`assets/icon.jpg` 列表图标、`args` 注入、`order/visible`、SD 整包备份、`on_button_click(k,e)` 签名修正。
- 验收：装一个带 2 个脚本 + 图标的包；APPS 列表显示中文名与图标、按 `order` 排序；`args` 在 Lua 里可读；SD 备份/恢复整包；按键回调按新签名工作（旧字符串签名也不炸）。

### P2（按需）

- SYSTEM/DATA 双根与 shadow、`storage.get/set`（每 app 4 KB）、`requires` 能力拦截 UI、sha256 校验、回滚（`/apps/publish?rollback=`）、商店目录页（复用 `catalog`）。

### 每阶段必跑的真机回归

```
GET  /api/system/status            # heap_internal > 5KB
GET  /api/apps/list                # 应用数与 current
POST /apps/deploy (云端)           # 包安装
GET  /api/display/shot             # 首帧非黑
GET  /api/apps/key?k=1&e=0         # MODE 退出
```

---

## 附录 A：`launcher.json` 字段校验表（实现时照抄）

| 检查 | 不通过的处理 |
|---|---|
| JSON 可解析且是 object | 跳过该包，日志 `invalid manifest` |
| `schema_version` 为整数 1 | 同上 |
| `id` 匹配 `^[A-Za-z0-9_-]{1,63}$` 且等于目录名 | 同上 |
| `display_name` 若存在必须非空字符串 | 同上 |
| `entry` 存在、相对、无 `..`/`\`/前导 `/`、`.lua` 结尾、文件可达 | 同上 |
| `icon` 若存在：相对 `.jpg|.jpeg`；文件缺失 → 置空回退默认 | 仅 warn，不跳过 |
| `args` 若存在必须是 object | 跳过该包 |
| `order` 若存在必须是整数；`visible` 若存在必须是布尔 | 跳过该包 |
| 清单 ≤4096 B | 跳过该包 |
| 未知字段 | 忽略，保留（不得在回写时删除） |

## 附录 B：`_metadata.json` 生成规则（网关侧）

```
files = 所有实际落盘文件的相对路径（按字典序，launcher.json 排第一）
file_meta[path] = { size, md5 }
total_size = Σ size
entry = launcher.json.entry
version = launcher.json.version
kind = "app"; name = launcher.json.id
```

约束：`files` 必须是字符串数组；`launcher.json` 必须在其中；`entry` 必须在其中；`total_size` 必须等于实际字节和（发布时校验，不一致拒绝发布）。

## 附录 C：源码索引（核对用）

| 主题 | 本地 | 官方 |
|---|---|---|
| 仓库/清单 | `main/middleware/miniapp/miniapp_store.c/.h` | `components/common/app_registry/src/app_registry.c` |
| 安装/启动/首帧 | `main/middleware/miniapp/miniapp_runtime.c:839` | `application/edge_agent/fatfs_image/system/apps/app_store/scripts/store_worker.lua` |
| MCP 工具 | `main/middleware/ai/ai_miniapp.c` | `components/claw_capabilities/cap_app_mgr/src/cap_app_mgr.c` |
| 云端发布 | `cloud/gateway/ws_gateway.py`（`MINIAPP_DIR` / `/miniapp/*`） | `_metadata.json` + `/raw/apps/<id>/…` |
| 生成规范 | `cloud/skills/pet-miniapp-lua/SKILL.md`、插件 `LUA_SDK` | `cap_app_mgr/skills/app_creator/{SKILL.md,references/app-package-spec.md}` |
| 包写作规则 | `docs/开发文档/S12_小应用Lua_API与生成规范.md` | `components/common/lua_module_builder/skills/lua_package_authoring/SKILL.md` |
| 运行记录 | `docs/开发文档/S13_Lua小应用子系统_实现说明.md` | https://esp-claw.com/zh-cn/reference-project/ |

## 附录 D：待决策项（需要拍板后才动手）

1. **目录名**：`/littlefs/apps`（推荐，对齐生态）还是保留 `miniapp`（改动更小但永久错位）？
2. **多脚本**：P1 是否开放受限 `require`（只允许包内 `scripts/*.lua`）？还是长期单文件？
3. **SYSTEM 根**：P0 先用 `builtin` 标记过渡，还是直接上 `apps_rom/` 双根？
4. **插件基线**：线上 20804 B 与仓库 23051 B 以哪份为准（改造前必须定）。
5. **配额**：512 KB 总 / 96 KB 单包是否够后续商店类应用（官方 dino 25 KB、clock 21 KB + icon，按 96 KB 有余量）。

---

## 附录 E：实施记录（2026-12-01）

已按拍板结论实施：**目录对齐 `apps/`、暂不开放 require（单脚本）、直接上 `apps_rom/` 双根、SD 整包同步**。

### E.1 设备端（固件）

| 文件 | 改动 |
|---|---|
| `miniapp_store.h/.c` | 重写仓库层：`/littlefs/apps` + `/littlefs/apps_rom` + legacy 只读兼容；`launcher.json` 用 cJSON 严格解析（schema_version/id/entry/icon/args/order/visible/4096B/未知字段忽略）；新增 `mi_pkg_begin/write/read/entry/commit/abort`（staging → 校验 → 原子整目录切换，旧包进 `.trash`）；`mi_store_save` 旧签名内部包装成 v2 单脚本包；ROM 单文件写 `mi_store_rom_save`；SD 整包镜像 `commit → /sdcard/apps/backup/<id>/`、开机只补缺失、`/sdcard/apps/<id>/` 整包导入、`/sdcard/miniapps/*.lua` legacy 导入；`mi_store_migrate_legacy()` 读旧写新 |
| `miniapp_runtime.c/.h` | `mi_req_t` 增 `pkg` 与包根 URL；通用 `http_get`（PSRAM、Content-Length 校验）；`install_pkg()` = 取 `_metadata.json` → 校验 `files[]`≤16/路径安全 → 逐文件下载 + `file_meta.size/md5` → 写 staging → 复检清单 → 候选 VM → commit → 开页/首帧；`args` 注入（cJSON→Lua table）；新增 `miniapp_runtime_install_pkg()`；新增 `on_button(k,e)` 派发（`on_button_click(name)` 保留）；单文件 v1 路径原样保留 |
| `miniapp_builtin.c` | 内置应用写 `apps_rom/`（用 `mi_store_rom_size` 判断是否需要刷新，不再被 DATA 版本误导）；开机先跑 legacy 迁移，再同步内置，最后 SD 补装 |
| `web_server.c` | 新增 `/api/apps/{list,launch,remove,install,publish,sd,import}`；`/api/apps/install` 兼容两种 body（JSON 包安装 / 纯 Lua legacy）；`/api/miniapp/*` 全部保留为别名；list 输出 `entry/order/visible/builtin` |
| `ai_miniapp.c` | 新增 MCP 工具 `self.miniapp.apps_install`（→ 动作 `apps_install`，参数 `id/version/name/base_url/size`，`base_url` 允许 https）；旧 `miniapp_install` 保留 |
| `tab_apps.c` | 按 `visible` 过滤；内置应用删除入口拒绝（"内置不可删"）；继续用 `display_name` 显示 |

### E.2 云端

| 文件 | 改动 |
|---|---|
| `cloud/gateway/ws_gateway.py` | 新增 `/apps/publish`、`/apps/deploy`（下发 `apps_install`）、`/apps/list`、`/apps/remove`；落盘 `static/apps/<id>/{launcher.json,scripts/,assets/,_metadata.json}`；自动补 `launcher.json`（display_name/version/args/order/visible/requires/catalog）；旧版本进 `.history/<id>/<ver>/`；`files` 保持官方**字符串数组** + 扩展 `file_meta{size,md5}`；`/miniapp/*` 一字未改 |
| `cloud/astrbot_plugin_pet_miniapp/main.py` | 默认走 `/apps/deploy`（`use_app_package=true`），模型仍只产 `scripts/main.lua`；新增可选参数 `description`（写入 catalog）；`REASON_MAP` 补 `bad_manifest/no_manifest/manifest_field/entry_missing/pkg_*`；`url` 改回 `package_url` |
| `cloud/skills/pet-miniapp-lua/SKILL.md` | 增包结构说明（launcher.json 云端生成、不要手写）、`on_button(k,e)` 新签名与兼容、装机端点更新 |
| `tools/export_esp_claw_pack.py` | 新增：校验官方规范 + 补 catalog/README，导出 `<out>/apps/<id>/`（可直接提 PR 到 skills-lab） |
| `tools/migrate_legacy_miniapps.py` | 新增：把旧 `static/miniapps/<id>-<ver>.lua` 迁成官方目录包（幂等，旧文件保留） |

### E.3 线上实测（已完成）

```
systemctl restart pet-gateway        → active
GET  /apps/list                      → 5 个包（cloud_catch/cloud_whack/counter/demo_clock/test_pipe）
GET  /static/apps/counter/_metadata.json  → files=[launcher.json,scripts/main.lua]，file_meta 带 size/md5
POST /apps/publish (code 单脚本)     → ok，落盘 3 文件 + 自动 catalog（自检后已删除）
旧 GET /static/miniapps/counter-v1.lua → 200（legacy 链路未破坏）
docker restart astrbot               → "Added llm tool: pet_miniapp_build"，插件加载正常
```

### E.4 烧录后的真机验证（按项目约定，编译烧录由你执行）

```text
# 1) 串口日志应出现（按顺序）
[migrate] legacy migrated N app(s)           # 有旧 /littlefs/miniapp 时
[MI_STORE] committed snake (...) -> /littlefs/apps_rom
[MI_BUILTIN] boot sync done: new=...
# 2) 仓库与列表
curl http://<ip>/api/apps/list               # 应有内置 4 + 已装应用，字段含 entry/order/visible/builtin
# 3) v2 包安装（走网关，等价于云端 apps_install）
curl -X POST http://<ip>/api/apps/install \
  -d '{"id":"counter","base_url":"http://120.76.230.17:8081/static/apps/counter","size":2493}'
# 4) 首帧与退出
curl -o shot.jpg http://<ip>/api/display/shot        # 非黑
curl "http://<ip>/api/miniapp/key?k=1&e=2"           # MODE 退出
# 5) SD 整包
curl http://<ip>/api/apps/sd                          # 应能列出 /sdcard/apps/backup/<id>
curl -X POST "http://<ip>/api/apps/import?name=counter"   # 从 /sdcard/apps/counter/ 整包导入
```

### E.5 生态互通的两个方向

- **我们 → 乐鑫生态**：网关包已与官方同构；`python tools/export_esp_claw_pack.py --src cloud/gateway/static/apps --out build/skillslab` 产出 `apps/<id>/{launcher.json,scripts/,README.md}`，可直接提 PR 到 `espressif/esp-claw-skills-lab`。
- **生态 → 我们**：设备按官方 `_metadata.json` 逐文件安装，`file_meta` 缺失时退化为"下载成功 + 清单校验"；SD 也支持整包目录直接拷入。

### E.6 已知边界（必须让用户知道）

1. **lvgl 类生态应用跑不了**：官方包大量 `require("lvgl")`，本设备只有 `screen/input/touch/sound`。格式能装、清单能过，但脚本编译会报 `bad_source`（或运行时报缺少全局）。目前**没有** `requires` 预检拦截（P2 项），装之前无法自动判断。
2. **图标只解析不渲染**：`icon` 已校验并写入 info，APPS 列表仍只显示文字（P2 再做 64×64 解码缓存）。
3. **未做编译验证**：按你的项目约定，编译与烧录由你执行；代码改动均为单文件局部，无新增组件依赖（`cJSON` 已在 `main/CMakeLists.txt` 的 REQUIRES 中）。
4. **AstrBot 已重启**：插件已加载，但设备若当时在线会重连一次 WS。

---

## 附录 F：能力预检 + 生态标注（A+B，2026-12-01）

背景：格式与协议互通后，生态包里大量 `require("lvgl")` 会在设备上编译失败。做 LVGL 兼容层
等于重造一个精简 LVGL（官方商店应用单文件就用 14 个 lvgl 符号、55 个对象方法，还串着
storage/json/thread/delay/image 五个模块），成本不可接受。改为**把边界前移到安装阶段**。

### F.1 判定规则

| 情形 | 结果 |
|---|---|
| `launcher.json.requires` 含白名单外模块 | 拒装，`unsupported_module:<mod>` |
| 脚本里直接 `require("x")` | 拒装，`unsupported_module:x` |
| `pcall(require, "x")` 形式（软依赖） | 放过，允许包自己降级 |
| `require("screen")` 这类本机有的模块 | 拒装，`require_style:screen`（提示改全局写法） |

白名单：`screen / input / touch / sound / app / table / string / math / utf8 / _G`。
**`require` 仍然不加载任何文件**（延续"暂不开放"），因此用 require 写法拿本机模块也会得到 nil，
故单列 `require_style` 原因而不是假装支持。

### F.2 落点

| 端 | 文件 | 改动 |
|---|---|---|
| 设备 | `miniapp_store.c/.h` | `mi_app_info_t` 增 `requires`；`parse_manifest` 解析 requires 数组 → 逗号串；新增 `mi_pkg_check_modules`（扫清单 + `scripts/*.lua` + entry）与 `mi_src_check_require`（文本扫描，跳过 pcall 软依赖）；清单写入统一带 `"runtime":"claw-screen"` |
| 设备 | `miniapp_runtime.c` | v2 包在 `mi_pkg_entry` 之后、编译之前预检；单文件安装（旧 `/miniapp/deploy`）在编译前预检源码 |
| 设备 | `web_server.c` | `/api/apps/list` 增 `requires` 字段（运维/插件可见） |
| 云端 | `ws_gateway.py` | `_scan_requires()` 扫包内 .lua 自动补 requires；`runtime="claw-screen"` 同时写 launcher.json 与 `_metadata.json`；`/apps/list` 透出 requires/runtime；含非白名单模块时打 WARNING（不阻断发布） |
| 云端 | 插件 `main.py` | `REASON_MAP` 增 `unsupported_module` / `require_style`；按 `reason:mod` 前缀生成"缺哪个模块、怎么改"的话术；LUA_SDK 明确"写 require 会在安装阶段被拒" |
| 工具 | `export_esp_claw_pack.py` | 导出时扫 require 把 `requires` 写准、补 `runtime`；README 增"兼容性"段，说明本包在 pet_companion 可跑、lvgl 包会被拒 |
| 工具 | `refresh_app_meta.py`（新增） | 历史包元数据升级用：重写 launcher.json 的 runtime/requires，重算 `_metadata.json` 的 files/file_meta/total_size，不动脚本与版本号 |

### F.3 实测（线上，2026-12-01）

```
# 历史包刷新（5 个）
ok cloud_catch/cloud_whack/counter/demo_clock/test_pipe: runtime=claw-screen requires=['screen','touch','input','sound']

# 探针包（脚本里 require("lvgl") + require("storage")）
POST /apps/publish          → ok
launcher.json.requires      → ["screen","touch","input","sound","lvgl","storage"]   ← 自动识别
/apps/list                  → requires/runtime 均透出
网关日志                     → WARNING eco_probe: requires ['lvgl','storage'] 本机没有，设备侧会以 unsupported_module 拒绝安装
POST /apps/remove           → ok（探针已删除）
```

设备侧预检（`unsupported_module` 回执）需烧录后验证：

```text
curl -X POST http://<ip>/api/apps/install \
  -d '{"id":"eco_probe","base_url":"http://120.76.230.17:8081/static/apps/eco_probe","size":788}'
# 期望：{"ok":false,"reason":"unsupported_module:lvgl","app":"eco_probe"}，且 /api/apps/list 里没有它
```

### F.4 仍然存在的边界

1. **不做 LVGL 兼容层**（方案 C 挂起）：生态里真正的 lvgl 应用仍然不能在设备上运行，
   但现在会"明确拒装 + 说清缺哪个模块"，不会再出现"装上了打不开"。
2. **`require` 依旧不加载文件**：多脚本生态包（`require("./util")`）会被 `unsupported_module:./util` 拒绝。
3. ~~**图标仍未渲染**：`icon` 只解析校验，APPS 列表仍为文字（P2）。~~ 已于 2026-12-17 闭环：
   APPS/商店列表按 `launcher.json.icon` 读取 64×64 封面；云端 `pet_miniapp` 插件自动绘制
   `assets/icon.jpg`（详见下方 §G）。
4. **预检是文本扫描**：动态拼接的 `require(var)` 扫不到，这类包会在编译阶段报 `bad_source` 兜底。

---

## G. 云端自动封面与 v2 下发闭环（2026-12-17 收尾）

### G.1 `/apps/deploy` 动作名对齐

- 网关原先把 v2 包安装动作写成 `apps_install`，与固件 MCP 工具暴露名
  `miniapp_apps_install`（`self.miniapp.apps_install`）不一致，设备不识别导致 60 s 超时。
- 已改为 `miniapp_apps_install`；下发前检查设备 caps，缺该动作返回
  `{"ok":false,"reason":"device_no_app_package","published":...}`；`/health` 暴露
  `apps_v2: true` 与 `apps_v2_action: "miniapp_apps_install"` 便于线上确认版本。

### G.2 云端封面生成（64×64）

- `astrbot_plugin_pet_miniapp/main.py` 新增 `_make_cover(name, app_id, glyph)`：
  按应用名/id 关键词选渐变色主题，128×128 超采样绘制圆角描边 + 居中主字（带投影），
  最后 LANCZOS 缩为 **64×64 JPEG** 写入 `assets/icon.jpg`，随 `files` 一起 POST `/apps/deploy`。
- 主字优先取工具可选参数 `cover`（1 字符），否则取 `name` 首字；模型无需生成图片。
- 固件 `miniapp_icon.c` 解码缓冲上限为 `64×64×8`（RGB888 约 104×104），
  128×128 原图会被静默放弃并显示 `LUA` 占位；统一 64×64 后 APPS/商店显示正常。
- 网关 `_app_manifest()` 在 `icon not in files` 时告警并回退；`assets/icon.jpg` 存在则自动写
  `launcher.json.icon = "assets/icon.jpg"`。

### G.3 真机结论

- 一句话生成 `rps` / `guessnum` / `whackamole` 均成功发布、安装并自动启动；
- MODE 退出后新应用在 APPS 列表自动出现并显示云端封面（`石` / `猜` 主字）；
- 历史无封面包（`timer` / `catchcandy` 旧版）重新生成即可带封面。

