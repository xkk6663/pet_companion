# 一句话生成小应用（astrbot_plugin_pet_miniapp）

让大肥鱼听一句话，就给桌上的 ESP32 桌宠**现场写一个 Lua 小应用、生成应用封面、
下发到设备并自动跑起来**。

```
用户："给桌宠做个猜数字小游戏"
   │
LLM（照 TOOL_DESC / LUA_SDK 写 scripts/main.lua）
   └─ pet_miniapp_build(name, code, id?, version?, description?, cover?)
        ├─ 静态预检：全局 on_tick / 禁 require / 禁 io.os… / 需 begin+present
        ├─ 云端绘制 64×64 封面 assets/icon.jpg（主字 = cover 或 name 首字）
        └─ POST 网关 /apps/deploy {session_id,id,version,name,files[],timeout}
              ├─ 网关落盘 static/apps/<id>/
              │    launcher.json · scripts/main.lua · assets/icon.jpg · _metadata.json
              └─ 下发 action miniapp_apps_install {id,version,name,base_url,size}
                    └─ 设备拉清单 → 逐文件下载 staging → 校验 size/md5
                       → 候选 VM 跑首帧 → 原子切换 /littlefs/apps/<id> → 自动启动
```

## 网关接口

| 接口 | 入参 | 作用 |
| --- | --- | --- |
| `POST /apps/deploy` | `session_id,id,version,name,files[],description?,timeout?` | **v2 默认**：按 ESP-Claw 官方 App 包落盘并下发 `miniapp_apps_install` |
| `POST /apps/publish` | 同上（无 `session_id`） | 只落盘不安装，返回 `package_url/total_size` 等 |
| `POST /miniapp/deploy` | `session_id,id,version,name,code` | legacy 单文件回退（`miniapp_install`），仅在 `use_app_package=false` 时使用 |
| `GET /apps/list` | — | 查看已发布包清单（运维/自检） |
| `GET /health` | — | 看 `apps_v2=true` 与 `apps_v2_action="miniapp_apps_install"` 确认网关版本 |

`files` 每项为 `{"path": "scripts/main.lua", "text": "..."}` 或
`{"path": "assets/icon.jpg", "base64": "..."}`。网关自动补全
`launcher.json`（`entry` / `display_name` / `version` / `icon` / `catalog` / `requires`）
与 `_metadata.json`（`files[]` / `file_meta{size,md5}` / `total_size`）。

网关 `config.json` 必须有公网可达的 `public_base`（设备在 NAT 后，不能靠请求头猜）：

```json
"public_base": "http://<你的网关公网地址>:8081"
```

另外 `GET /health` 返回的 `caps` 中应包含 `miniapp_apps_install`；若设备固件只有
`miniapp_install`，网关返回 `device_no_app_package`，插件会明确提示升级固件。

## 安装

```bash
bash install.sh --restart      # 拷到 /opt/astrbot/data/plugins/ 并重启 astrbot
```

装好后在 WebUI → 插件 里能看到「一句话生成小应用」，配置项：

- `enabled`：默认开启；关闭会摘除 `pet_miniapp_build` 工具；
- `gateway_base`：容器内访问宿主机，默认 `http://172.18.0.1:8081`；
- `default_session_id`：留空即可，优先从会话 `xz-s31-*` 识别，其次问网关 `/caps`、`/health` 自动选单设备；
- `max_code_bytes`：默认 8192（固件硬上限 64KB，越小成功率越高）；
- `deploy_timeout`：默认 60s（下载 App 包 + 校验 + 编译候选项 + 首帧）；
- `use_app_package`：默认 `true`（v2 官方包）；`false` 回退旧单文件接口。

## 指令

| 指令 | 作用 |
| --- | --- |
| `/小应用` | 看插件状态、设备是否在线、`miniapp_apps_install` / `miniapp_install` 是否在 caps 里、上次下发结果 |
| `/小应用开关` | 临时停用/启用（`remove_func` 后工具从模型可用列表消失） |
| `/小应用示例` | 下发内置「计数器」示例，用于验证整条链路 |

## 应用封面

- 模型只写 Lua，不用自己生成图片；传 `cover`（1 个主题字，如 `糖` / `钟` / `蛇` / `算`）
  可指定封面主字，不传取应用名首字。
- 插件用 Pillow 绘制 128×128 超采样图（按关键词选渐变主题 + 圆角描边 + 居中白字带投影），
  LANCZOS 缩到 **64×64 JPEG** 写入 `assets/icon.jpg`；固件 `miniapp_icon.c` 按 64×64 解码展示。
  （128×128 原图会超出固件解码缓冲上限 `64×64×8`，被静默放弃并显示 `LUA` 占位。）
- 网关校验 `icon` 在包内后写入 `launcher.json.icon`；设备安装后在 APPS / 商店列表显示。

## 静态预检与行为约定

调用网关前先做便宜的结构性检查，把可预见的设备拒绝挡在云端：

- `local function on_tick` 或缺少全局 `function on_tick`；
- 出现 `require(...)`（设备不开放 require，安装阶段即拒）；
- 使用禁用命名空间 `io/os/debug/package/coroutine`；
- 缺少 `screen.begin` / `screen.present`。

错误回执必须原样转述，禁止模型把失败圆成"装好了"：

| 设备/网关回执 | 插件返回给模型的话术要点 |
| --- | --- |
| `bad_source` | Lua 编译失败，设备已回滚，旧应用保持不变 |
| `no_frame` | 编译通过但首帧未 `present`，提醒把刷新累加器初值设大 |
| `unsupported_module:<m>` / `require_style` | 说明本机无该模块/不开放 require，怎么改 |
| `bad_manifest` / `manifest_field` / `entry_missing` / `pkg_write` / `pkg_too_large` / `oom` | 逐项给出原因，旧应用保持不变 |
| `device_offline` | 源码已发布到网关但设备没连上，未下发 |
| `device_no_app_package` | 设备缺 `miniapp_apps_install`，提示升级固件 |
| `runtime_not_enabled` | 旧固件 Lua 运行时未启用，明确没跑起来 |

## 实测闭环（2026-12-17）

通过 AstrBot 一句话生成的实机验收应用：

- `石头剪刀布`（`rps`）— 三按钮触摸、胜负判定、MODE 退出；
- `猜数字`（`guessnum`）— 1~9 九宫格按钮、大小提示；
- `打地鼠`（`whackamole`）— 九洞触摸打地鼠、计时计分。

设备退出应用后 APPS 列表自动刷新出现新应用与云端生成的封面（`石` / `猜` / `鼠` 主字图标）。

## 维护说明

- `LUA_SDK` / `TOOL_DESC` 必须与固件实际 Lua 绑定一致（以固件为准）；
- 修改 `main.py` / `metadata.yaml` / `_conf_schema.json` 后执行 `install.sh --restart` 或在 WebUI 重载；
  本地仓库与服务器 `/opt/astrbot/data/plugins/astrbot_plugin_pet_miniapp/` 保持一致；
- 相关文档：`docs/开发文档/S13_Lua小应用子系统_实现说明.md`、
  `S16_Lua小应用包格式对齐ESP-Claw官方生态_技术方案.md`、`S17_Lua小应用业务整体移植_可执行计划.md`。
