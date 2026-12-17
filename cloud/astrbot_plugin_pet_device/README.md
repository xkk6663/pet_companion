# 桌宠设备工具（astrbot_plugin_pet_device）

把 ESP32 桌宠的物理能力注册成大肥鱼的 LLM 工具（function calling）。

```
用户："打个卡 / 放首晴天 / 换张壁纸"
   │
LLM 决定调用 pet_punch / pet_music / pet_wallpaper …
   │
插件 POST 网关 /action {session_id, name, args, timeout}
   │
网关 WS 下发 {"type":"action"} → 设备 ai_action.c 执行 → 回执 action_result
   │
插件把真实结论交回 LLM
```

## 能力表：设备自述，不写死在云端

- 设备连上网关后先上行 `caps`（固件 `ai_action.c` 的 `TOOLS[]` 是唯一真相）。
- 插件启动后每 45 s 拉 `GET /caps`，把每个动作注册为 `pet_<name>`：
  - 首次/设备未上报时先用内置 `_DEFAULT_TOOLS` 兜底（打卡 / 拍照 / 点歌 / 换壁纸 / 音量），
    避免刚重启 AstrBot 出现"大肥鱼突然说没手"的空窗；
  - 设备离线时保留现有注册，不把工具下线；
  - 能力表缩水或改名时，用 `remove_func()` 摘掉不复存在的工具；
  - 另提供内置 `pet_status`：查询在线设备数与自报能力。
- 因此**固件加一个动作，只改固件**，插件与网关不用改代码。

## 会话识别

设备会话 `session_id` 形如 `xz-s31-<mac4>`。AstrBot 事件里的 `unified_msg_origin`
是 `webchat:FriendMessage:webchat!xiao1!xz-s31-fc50`，取最后一个 `!` 后的部分；
面板网页会话是 uuid，因此不会被误判为设备会话。

> 当前实现依赖 `!` 分隔符（与 webchat 渠道一致）；若走 API/其它渠道接入设备会话，
> 需要像 `astrbot_plugin_pet_miniapp._sid()` 一样按多种分隔符切词。

## 安装

```bash
bash install.sh --restart      # 拷到 /opt/astrbot/data/plugins/ 并重启 astrbot
```

挂载位置：宿主机 `/opt/astrbot/data/plugins/astrbot_plugin_pet_device/`，
容器内 `/AstrBot/data/plugins/astrbot_plugin_pet_device/`。

## 配置与日志

- 网关地址默认 `http://172.18.0.1:8081`（容器访问宿主机 docker bridge），
  修改 `main.py` 顶部 `GATEWAY` 常量；
- 设备侧一次性上报 caps 后，插件日志出现：
  `[pet_device] 能力表已同步：['punch','capture','music',...]`；
- 工具调用日志：`[pet_device] punch -> ok=True data=...`；
- 设备离线/失败时返回 JSON `{ok:false, reason:...}`，明确告诉模型不要编造成功。

## 排查

| 现象 | 检查 |
|---|---|
| 说"打个卡"模型不动手 | AstrBot 日志看 `[pet_device] 能力表已同步` 是否出现；`GET :8081/caps` 是否有设备 |
| 工具调了但失败 | 网关日志看是否下发 `action` 与 `action_result`；插件日志看 `ok=False` 原因 |
| 网页/API 会话里调用失败 | 当前会话不是设备会话，返回 `当前会话不是桌宠设备` 属预期 |
| 工具名冲突 | 设备动作 `status` 被跳过，避免覆盖内置 `pet_status` |
