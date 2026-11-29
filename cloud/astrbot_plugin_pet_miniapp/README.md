# 一句话生成小应用（astrbot_plugin_pet_miniapp）

让大肥鱼在微信里听一句话，就给桌上的 ESP32 桌宠**现场写一个 Lua 小应用**并装上去跑。

```
用户："给桌宠做个番茄钟"
   │
LLM（照 TOOL_DESC 里的 Lua 速查表写码）
   └─ pet_miniapp_build(name, code, id?, version?)
        └─ POST 网关 /miniapp/deploy
              ├─ 落盘 static/miniapps/<id>-<version>.lua，算 MD5
              └─ 下发 action miniapp_install {id,version,name,url,size,hash}
                    └─ 设备下载 → 验长度+MD5 → 候选 VM 跑 on_start/on_tick → 提交首帧
```

## 依赖（云端，先落地）

网关 `ws_gateway.py` 需带这两个接口（S12 §4.1）：

| 接口 | 入参 | 作用 |
| --- | --- | --- |
| `POST /miniapp/publish` | `id, version, code` | 只落盘，返回 `url/size/hash` |
| `POST /miniapp/deploy` | `session_id, id, version, name, code` | 落盘 + 下发 `miniapp_install` |

网关 `config.json` 要加一项（设备在 NAT 后，必须给公网可达前缀，不能靠请求头猜）：

```json
"public_base": "http://<你的网关公网地址>:8081"
```

## 安装

```bash
bash install.sh --restart      # 拷到 /opt/astrbot/data/plugins/ 并重启 astrbot
```

装好后在 WebUI → 插件 里能看到「一句话生成小应用」，配置项：

- `gateway_base`：容器内访问宿主机，默认 `http://172.18.0.1:8081`
- `max_code_bytes`：默认 8192（固件硬上限 64KB，越小成功率越高）
- `deploy_timeout`：默认 60s（下载 + 编译 + 首帧）
- `default_session_id`：留空即可，设备会话按 `xz-s31-` 前缀自动识别

## 指令

| 指令 | 作用 |
| --- | --- |
| `/小应用` | 看插件状态、设备是否在线、`miniapp_install` 在不在 caps 里 |
| `/小应用开关` | 临时停用/启用（会真的 `remove_func`，工具从模型可用列表消失） |
| `/小应用示例` | 下发内置「计数器」示例，用来验证整条链路 |

## 行为约定

- 设备回 `runtime_not_enabled`（固件 Lua 运行时未落地）时，插件明确告诉模型
  **"代码写好了但没跑起来"**，禁止模型说成"已经装好了"；
- `bad_hash / bad_size / too_large / http_fail / bad_source` 一律原样转述，旧应用保持不变；
- 设备离线：源码进网关但不下发，回复里说清楚。

## 待办（与固件里程碑对应）

- M1：`components/lua` + install 骨架 + `screen` 绑定 → `runtime_not_enabled` 才会消失
- M2：`button/storage/json/led/clock/http` 绑定 → 速查表里的 API 才算全齐
- 速查表在 `main.py` 的 `LUA_SDK` 常量里，与固件绑定签名不一致时以固件为准同步改
