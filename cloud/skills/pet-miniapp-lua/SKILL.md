---
name: pet-miniapp-lua
description: 为 ESP32-S31-Korvo-1 桌面宠物写 Lua 小应用（800×480 触摸屏，SET=暂停 / MODE=退出 / VOL±=系统音量）。当用户要“一句话生成一个游戏/工具/小动画”“装到设备上玩”时使用；产出一段 Lua 源码（安装时即包内 scripts/main.lua），launcher.json 与 _metadata.json 由云端按 ESP-Claw 官方 App 包格式自动生成，并遵守本文的键位、性能与首帧约束。
---

# 写一个能跑起来的 Lua 小应用

设备是 ESP32-S31，800×480 触摸屏 + 扬声器，四键：SET / MODE / VOL- / VOL+。
Lua 运行在设备本地，**单脚本、无文件读写、无网络、无 require**，每 20ms 调一次 `on_tick(dt)`。
安装包遵循 **ESP-Claw 官方 App 包**：`<id>/{launcher.json, scripts/main.lua, assets/}`。
**你只写 `scripts/main.lua` 这一段源码**；`launcher.json`（含 display_name/catalog/args）、
`_metadata.json` 与 64×64 封面 `assets/icon.jpg` 由云端生成，不要手写、也不要自己写多文件。

## 硬规则（违反就会被拒装或黑屏）

1. **`on_tick` 必须是全局函数**（`function on_tick(dt)`），不能写 `local function on_tick`。
   可选钩子同理，也必须全局：
   - `on_button(k, e)`（推荐）：`k` 0=SET 1=MODE 2=VOL- 3=VOL+，`e` 0=按下 1=抬起 2=单击 3=双击 4=长按结束；
   - `on_button_click(name)`（老写法，仍兼容）：`name` 为 `"set"` / `"mode"` / `"vol_down"` / `"vol_up"`；
   - `on_touch(x, y, e)`。
2. **第一次 `on_tick` 必须已经 `screen.present()`**：设备用首帧判断“装成功了没有”，
   首帧不 present 会直接回 `no_frame` 并拒绝启动。
   做法：把刷新累加器初值给大（`acc = 1000`），第一 tick 立即画一帧，别等 33ms。
3. **SET(0) = 暂停/继续，MODE(1) = 退出（`app.exit()`），VOL-(2)/VOL+(3) 不要拿来做玩法**。
   按键事件 `e==0` 是按下，按下即响应最跟手。
4. **触摸是主交互**：`touch.pop()` 返回 `x,y,e`（0=按下 1=移动 2=抬起）。
   点屏**绝不能**触发暂停（会误触）；滑动判定用 ≥30–40px 的位移，越过阈值立刻响应。
5. **游戏画面里不写操作说明**（“按 SET 暂停”之类一律不要）。只保留必要的 HUD
   （分数 / 时间 / 暂停 / 结束）。键位说明放在 APPS 页，不放在游戏里。
6. **音效要稀疏**：`sound.beep(freq, ms)`，`ms ≤ 120`，两次至少隔 50ms。
   命中/得分才响，不要每帧响；不要用音效代替画面反馈。
7. 单帧预算：图元 ≤ 128 条、文本 ≤ 40 条、单条文本 ≤ 127 字节（中文按 3 字节/字）。
   超出会被静默丢弃。
8. 单次 `on_tick` 控制在 15ms 内：不要死循环、不要大表遍历、不要每帧拼长字符串。
   建议 30fps（`if acc >= 33 then acc = 0; draw() end`）。
9. 源码建议 ≤ 8KB（硬上限 64KB）。
10. 不要用 `io` / `os` / `package` / `require` / `debug` / `coroutine`，这些库没开。
    写 `require("lvgl")` 这类会在**安装阶段**就被设备拒绝（回执 `unsupported_module:lvgl`）；
    从乐鑫生态拉来的、依赖 lvgl / storage / json / thread 的包同理，不要照搬，要改成 screen API。

## API（只有这些，别猜）

```lua
screen.begin()                              -- 开帧，清空场景（黑底）
screen.rect(x,y,w,h,0xRRGGBB)
screen.circle(cx,cy,r,0xRRGGBB)
screen.line(x1,y1,x2,y2,0xRRGGBB,w)         -- w 1..4
screen.arc(cx,cy,r,a0,a1,0xRRGGBB,w)        -- 角度 0..360
screen.text(x,y,"文本",size,0xRRGGBB)       -- 返回写入字节数；size: <20→14px, 20..39→20px, ≥40→48px；含中文统一 28px
screen.present()                            -- 提交本帧，返回 true/false

input.pop()        -- k,e；没事件返回 nil。k:0=SET 1=MODE 2=VOL- 3=VOL+；e:0=按下 1=抬起 2=单击 3=双击 4=长按
input.count()
touch.pop()        -- x,y,e；e:0=按下 1=移动 2=抬起
touch.down()       -- 当前是否有手指
touch.count()
sound.beep(freq, ms)
app.exit()         -- 退出回 APPS
```

坐标原点左上，x 0–799，y 0–479；越界自动裁剪。
传给 `screen.*` 的坐标/宽高/半径/字号/线宽请使用**整数**（浮点用 `math.floor(x+0.5)` 取整）；
固件虽已容错取整，但整数坐标行为最稳。

## 渲染模型（决定手感）

场景每帧重建、按“脏矩形”重绘：**变化的区域才重画**。
每帧都铺一次全屏背景 `screen.rect(0,0,800,480,bg)` 会让整屏变脏，等于全屏重绘，
800×480 大约只有 25–35fps，还吃 CPU。推荐：

- 背景色用 `screen.begin()` 之后的默认黑底，或只在首帧铺一次全屏底；
- 之后每帧只画会动的元素（球、蛇身、方块、分数文本）；
- 静态装饰（边框、网格）能省就省，非画不可就少画几条。

## 模板（照这个改，别从零写）

```lua
local W, H = 800, 480
local score, paused, over = 0, false, false
local acc = 1000                    -- 首帧立即画：不要改成 0

local bx, by, bw, bh = 360, 200, 80, 80
local vx, vy = 4, 3

local function reset()
  score, paused, over = 0, false, false
  bx, by, bw, bh = 360, 200, 80, 80
  vx, vy = 4, 3
  acc = 1000
end

function on_start()                 -- 全局
  reset()
end

local function draw()
  screen.begin()
  screen.rect(bx, by, bw, bh, 0x38BDF8)
  screen.text(24, 18, "SCORE " .. score, 20, 0xFFFFFF)
  if paused then screen.text(330, 220, "PAUSED", 20, 0xFFD166) end
  if over  then screen.text(300, 200, "GAME OVER", 20, 0xFF6B6B) end
  screen.present()
end

function on_tick(dt)
  -- 触摸：按下即判定
  while true do
    local x, y, e = touch.pop()
    if x == nil then break end
    if e == 0 and not paused and not over then
      if x > bx - 20 and x < bx + bw + 20 and y > by - 20 and y < by + bh + 20 then
        score = score + 1
        sound.beep(1250, 50)
      end
    end
  end

  -- 按键：SET 暂停 / MODE 退出
  while true do
    local k, e = input.pop()
    if k == nil then break end
    if e == 0 then
      if k == 0 then paused = not paused; sound.beep(760, 60)
      elseif k == 1 then app.exit() end
    end
  end

  if not paused and not over then
    bx = bx + vx; by = by + vy
    if bx < 0 or bx > W - bw then vx = -vx end
    if by < 40 or by > H - bh then vy = -vy end
  end

  acc = acc + dt
  if acc >= 33 then acc = 0; draw() end
end
```

## 提交前的 10 条自检

1. `on_tick` 全局？`on_start` 全局？
2. 首个 tick 会不会 present？（`acc` 初值 ≥ 1000，或 on_start 里直接画一帧）
3. SET=暂停、MODE=`app.exit()`、VOL 不参与玩法？
4. 点屏不会暂停？
5. 滑动阈值 ≥30px、越阈值立即响应？
6. 画面里没有操作说明文字？
7. 每帧图元 <128、文本 <40、单条 <127 字节？
8. 音效 ≤120ms、间隔 ≥50ms、只在关键时刻响？
9. `on_tick` 里没有死循环/长字符串拼接？
10. 源码 <8KB？

## 装机

- 云端（v2，默认）：插件工具 `pet_miniapp_build` → `POST /apps/deploy`
  `{"session_id","id","version","name","description","files":[{"path":"scripts/main.lua","text":code}]}`
  → 插件自动生成 `assets/icon.jpg` 封面（可选 `cover` 指定主字）→ 网关生成 `launcher.json` +
  `_metadata.json` → 下发 `miniapp_apps_install` → 设备拉清单、逐文件下载、原子切换。
- 云端（legacy）：`POST /miniapp/deploy`（单文件 `<id>-<ver>.lua` + `miniapp_install`），仅回退时用。
- 本地自检：`POST /api/apps/install?id=&name=&version=`，body 直接是 Lua 源码；
  或 body 传包安装 JSON `{"id","base_url","size"}`。
- 设备清单：`GET /api/apps/list`（别名 `/api/miniapp/list`）；启动：`POST /api/apps/launch?id=`。

完整 API 表、字号规则、性能细节见仓库 `docs/开发文档/S12_小应用Lua_API与生成规范.md`。
