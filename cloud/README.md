# 云端侧代码（`cloud/`）

跑在服务器上的那部分。设备端只负责"在场"（录音、执行动作、上屏），智力全在这里：
网关做协议收敛与媒体归一化，AstrBot 做人格与工具编排，音源代理兜底曲库，
插件把设备能力 / 小应用生成接进大模型对话。

```
cloud/
├── gateway/                     FastAPI 网关（唯一入口 / 工具中继 / 媒体归一化 / App 包发布）
│   ├── ws_gateway.py            ★ 全部逻辑都在这一个文件里（单文件部署，方便热更）
│   ├── config.example.json      配置模板（密钥是占位符，真实值只放服务器）
│   ├── pet-gateway.service      systemd 单元（MemoryMax=256M）
│   ├── deploy_gateway.sh        服务器侧一键部署（建 venv / 装依赖 / 起服务）
│   └── create_gateway_key.sh    在 AstrBot 面板上换 abk_ 密钥（密码走环境变量/交互输入）
├── music_proxy/                 点歌音源代理（Docker，:8080；网易云 + 两个兜底源）
├── memory/                      S10 记忆工具：夜间抽取 / 保留期 / 查询 + systemd timer
├── astrbot_plugin_pet_device/   AstrBot 插件：设备能力自述 → LLM 工具（pet_punch 等）
├── astrbot_plugin_pet_memory/   AstrBot 插件：长期记忆（日报 / 查询工具）
├── astrbot_plugin_pet_miniapp/  AstrBot 插件：一句话生成 Lua 小应用 + 自动封面
└── skills/pet-miniapp-lua/      Lua 小应用生成规范（SKILL.md，与插件 LUA_SDK 同步）
```

配套的 App 包运维工具在仓库 `tools/`（与服务器 `/opt/pet_gateway/` 同源）：

| 工具 | 作用 |
| --- | --- |
| `tools/export_esp_claw_pack.py` | 校验并导出 ESP-Claw 官方目录包（`apps/<id>/`） |
| `tools/migrate_legacy_miniapps.py` | 旧单文件 `static/miniapps/<id>-<ver>.lua` → `static/apps/<id>/` |
| `tools/refresh_app_meta.py` | 刷新历史包的 `launcher.json` / `_metadata.json` 元数据 |

## 首次部署顺序

顺序不能反：网关启动时要直读 AstrBot 的 `cmd_config.json` 复用 TTS/STT provider。

1. **AstrBot**（容器 `:6185`）：配好 LLM / TTS / STT / VLM / embedding，装「大肥鱼」人格，
   在面板「设置 → API 密钥」建一把 `abk_` 开头的 key（scopes：`chat` / `im` / `file`）。
2. **网关**：把 `gateway/` 下的 `ws_gateway.py`、`config.example.json`（在服务器上改名为 `config.json`
   并填入真实 key 与 `public_base`）、`pet-gateway.service` 一起放到服务器 `/tmp/gw/`，然后 `bash deploy_gateway.sh`。
3. **音源代理**：`cd music_proxy && cp .env.example .env && docker compose up -d`（:8080）。
4. **记忆工具**：`bash memory/deploy_memory.sh`（复用网关的 venv，装 systemd unit + timer）。
5. **AstrBot 插件**：
   ```bash
   cd astrbot_plugin_pet_device  && bash install.sh --restart   # 设备动作工具
   cd ../astrbot_plugin_pet_memory  && bash install.sh --restart # 长期记忆
   cd ../astrbot_plugin_pet_miniapp && bash install.sh --restart # 一句话生成小应用
   ```
   三个插件分别落到 `/opt/astrbot/data/plugins/`（容器内 `/AstrBot/data/plugins/`）。

## 小应用生成链路（v2 App 包，2026-12-17 闭环）

```
AstrBot 大模型（pet_miniapp_build）
  → 插件：静态预检 + 自动绘制 64×64 封面 assets/icon.jpg
  → POST 网关 /apps/deploy（幂等发布 static/apps/<id>/，含 launcher.json / scripts/main.lua / _metadata.json）
  → 网关下发 action miniapp_apps_install（不是旧名 apps_install）
  → 设备下载清单与文件、校验 size/md5、候选 VM 跑首帧、原子切到 /littlefs/apps/<id> 并启动
```

关键约定：

- 网关动作名必须是 **`miniapp_apps_install`**（对应固件 MCP 工具 `self.miniapp.apps_install`）；
  旧单文件接口 `/miniapp/deploy` 用 `miniapp_install`，仅作回退。
- 设备 `caps` 缺 `miniapp_apps_install` 时 `/apps/deploy` 返回
  `{"ok":false,"reason":"device_no_app_package","published":...}`，插件提示升级固件。
- `/health` 里的 `apps_v2: true` 与 `apps_v2_action: "miniapp_apps_install"` 用来确认线上版本。
- 应用封面由插件生成 **64×64** JPEG（先 128 超采样再 LANCZOS 缩），因为固件
  `miniapp_icon.c` 解码缓冲上限为 `64×64×8`，128×128 会被静默放弃显示 `LUA` 占位。
- 固件 `commit_root()` 提交成功会调用 `mi_store_notify_changed()`，APPS 页 1 s 内自动重扫，
  新应用无需切 tab 即可出现。

## 需要自备、但绝不入库的东西

| 东西 | 放哪 | 仓库里的样子 |
|---|---|---|
| AstrBot `abk_` API key | 服务器 `/opt/pet_gateway/config.json`（`chmod 600`） | `abk_xxx_填入真实值` |
| AstrBot 面板密码 | 只在部署终端输入（`create_gateway_key.sh` 读环境变量/交互输入） | 不保存 |
| 服务器 SSH 私钥 | 本机 `~/.ssh/<key>.pem`，用完删副本 | 文档里写 `~/.ssh/<key>.pem` |
| 网易云 / 音源 token | 服务器 `music_proxy/.env` | `.env.example` 里是空串 |
| 服务器地址、实例 ID | 只在服务器与本地终端 / `config.json` | 模板写 `<server>` / `<instance-id>` |

`deploy_gateway.sh` 有一处刻意设计：**`config.json` 已存在就绝不覆盖**。
否则每次部署都会把线上的真实 key 冲成模板里的占位符，网关静默 401，设备表现为"能连上但一句话不回"。

> 安全提醒：若旧版本 `create_gateway_key.sh` 曾把面板密码写进文件，或仓库曾提交过真实 IP/密钥，
> 请立即在 AstrBot WebUI 修改面板密码、吊销并重新签发 `abk_` key，再清理 git 历史中的旧文件。

## 自检

```bash
curl -s http://127.0.0.1:8081/health          # {"ok":true,"tts":true,"stt":true,"apps_v2":true,...}
systemctl --no-pager status pet-gateway        # active (running)
tail -f /opt/pet_gateway/gateway.log           # [GW] 帧级日志

# 设备在线时确认 v2 动作名与已发布包
curl -s http://127.0.0.1:8081/caps             # tools 含 miniapp_apps_install
curl -s http://127.0.0.1:8081/apps/list
```

仓库内还能脱机跑网关的纯函数单测（不发真实网络请求）：

```bash
python -m pytest tests/unit/test_gateway_protocol.py tests/unit/test_gateway_api.py -q
```

## 与设备端的分界

| 归这里（云端） | 归设备端（`main/`） |
|---|---|
| ASR / LLM / TTS / 生图 / 记忆 / 写 Lua 小应用 | 录音、上屏、执行动作、回执 |
| 把 GIF/PNG 归一化成设备吃得下的 baseline JPEG | 只解 baseline JPEG（≤1M 像素 / ≤1200 KB） |
| 工具中继（`POST /action` 同步等回执）与 App 包发布 | 动作表（`ai_action.c`）、包安装与 Lua 沙箱运行时 |
| 生成 64×64 应用封面并写入 `launcher.json.icon` | APPS / 商店列表渲染图标（`mi_icon_get`） |
| 断线重试、降级兜底 | 1s→30s 指数退避重连 |

设计动机与完整时序见 [`docs/开发文档/架构分析.md`](../docs/开发文档/架构分析.md)、
[`docs/开发文档/S9_云端网关_开发文档.md`](../docs/开发文档/S9_云端网关_开发文档.md)、
[`docs/开发文档/S13_Lua小应用子系统_实现说明.md`](../docs/开发文档/S13_Lua小应用子系统_实现说明.md)。
