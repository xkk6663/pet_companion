# 云端恢复的 Lua 小应用

2026-11-30 从 `root@120.76.230.17:/opt/pet_gateway/static/miniapps` 拉回。
这些是云端 `/miniapp/deploy` 落盘的原始源码，已按原 id / 版本重新下发到设备。

| 文件 | 应用 id | 屏上名称 | 版本 | 状态 |
|---|---|---|---|---|
| `cloud_whack-1.lua` | `cloud_whack` | 打地鼠 | 1 | 已装回并运行验证 |
| `cloud_catch-1.lua` | `cloud_catch` | 接方块 | 1 | 已装回并运行验证 |
| `counter-v1.lua` | `counter` | 计数器 | v1 | 已装回并运行验证 |
| `demo_clock-1.lua` | `demo_clock` | 时钟 | 1 | 已装回并运行验证 |
| `test_pipe-v1.lua` | `test_pipe` | 管线测试 | v1 | 仅保留源码，未装回（部署自检用） |

设备侧已安装的应用现在共 8 个：4 个内置 + 上面 4 个恢复应用。
恢复应用已自动镜像到 `/sdcard/miniapps/backup/`，以后 `storage-flash` 后可由开机任务补装。

> `counter-v1.lua` 画面底部仍带“SET 加一 MODE 清零”的操作提示，
> 这是旧版应用自身文案；按当前小应用规范，游戏画面内不应写操作说明。
