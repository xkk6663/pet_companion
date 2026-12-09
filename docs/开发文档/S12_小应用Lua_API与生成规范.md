# S12 小应用 Lua API 与「一句话生成」规范

> 面向两类读者：
> 1. **云端生成器**（AstrBot 插件 / 任何 LLM prompt）——照本文写代码，别猜 API；
> 2. **固件开发者**——本文与 `main/middleware/miniapp/` 的真实实现对齐，改绑定必须同步改本文与
>    `cloud/astrbot_plugin_pet_miniapp/main.py` 的 `LUA_SDK`。

设备事实（不要虚构）：ESP32-S31-Korvo-1，800×480 RGB 触摸屏，四键 SET / MODE / VOL- / VOL+，
有扬声器（音效可用）、RGB 灯（Lua 暂未开放）、无摄像头权限。

**生成侧的两个入口**
- 云端 LLM：`cloud/skills/pet-miniapp-lua/SKILL.md`（精简版硬规则 + 模板 + 自检，可直接作为系统提示）；
  插件注入的长版提示在 `cloud/astrbot_plugin_pet_miniapp/main.py` 的 `LUA_SDK` / `TOOL_DESC`。
- 本地调试：`POST /api/miniapp/install?id=&name=&version=`，body 直接是 Lua 源码；
  装完 `POST /api/miniapp/launch?id=` 启动。

**APPS 页交互（2026-11-29 定版）**：列表只显示应用名；第一次点行=选中（青色描边），
已选中的行再点一次=直接打开；右上角“删除”需连点两次确认；列表不显示任何操作说明文字，
说明由语音/APPS 页承担，游戏画面里不写。

---

## 1. 生命周期

```lua
function on_start() end          -- 可选：VM 载入后调一次
function on_tick(dt) end         -- 必须：约每 20ms 调一次（dt 固定 20，单位 ms）
function on_button(k, e) end        -- 可选：按键回调（推荐）。k:0=SET 1=MODE 2=VOL- 3=VOL+；
                                    -- e:0=按下 1=抬起 2=单击 3=双击 4=长按结束
function on_button_click(name) end  -- 可选：老写法（仍兼容），name="set"/"mode"/"vol_down"/"vol_up"。与 input.pop() 二选一，别混用
function on_touch(x, y, e) end      -- 可选：触摸回调（与 touch.pop() 二选一）
```

- `on_tick` 必须有。里面**不许**死循环、`while true do end`、长时间阻塞；
  单次执行控制在 ~15ms 内，超了会掉帧（渲染与输入都在等它）。
- **钩子必须是全局函数**：`local function on_tick` / `local function on_start` 运行时看不见，
  等于没定义（装进去也启动不了）。写 `function on_tick(dt)`。
- **首个 `on_tick` 必须 `screen.present()`**：设备用首帧判断"装成功没有"，首帧不提交会回
  `no_frame` 并拒绝启动。刷新累加器给大初值（`acc = 1000`），第一个 tick 立刻画一帧；
  注意 `reset()` 这类函数里别把 `acc` 又置回 0（2026-11-29 实测踩过）。
- 应用启动时设备会自动切到全屏画布；退出后回主界面，APPS 列表里可再次启动。
- 应用不能自己开新页面、不能读写文件、不能联网。

## 2. 画面 API（每帧重新画，不保留对象）

| API | 说明 |
|---|---|
| `screen.begin()` | 开一帧，清空场景（默认黑底） |
| `screen.rect(x,y,w,h,color)` | 实心矩形，`color=0xRRGGBB` |
| `screen.circle(cx,cy,r,color)` | 实心圆 |
| `screen.line(x1,y1,x2,y2,color,w)` | 线，`w` 1–4 |
| `screen.arc(cx,cy,r,a0,a1,color,w)` | 圆弧，角度 0–360，顺时针 |
| `screen.text(x,y,"文本",size,color)` | 返回实际写入字节数；见下 |
| `screen.present()` | 提交本帧（**必须调**，否则不刷新），返回 true/false |

坐标系：原点左上，x 0–799，y 0–479。越界图元会被裁掉，不报错。

### 文本字号（真实规则）

- 纯 ASCII：`size < 20` → 14px；`20 ≤ size < 40` → 20px；`size ≥ 40` → 48px。
- 含中文（任何非 ASCII）：统一 28px 中文字体，`size` 只影响排版估算，不改字形大小。
- 单条文本上限 **127 字节**（约 40 个汉字 / 127 个 ASCII），超出截断。
- 一帧文本条数上限 **40**；图元上限 **128**。超出的调用被丢弃（不报错）。
- 没有 `text_align`、没有自动换行、没有字体文件选择。居中请自己按估算宽度算 x。

### 渲染特性与性能

- 引擎是「场景 + 脏区」：只有变化的矩形区域重绘。**每帧都 `screen.rect(0,0,800,480,bg)`
  会让整屏变脏，等于每帧全屏重绘**，800×480 下约 25–38fps 上限，且吃 CPU。
  静态背景请只在 `on_start` 里画一次？——不行，场景每帧重建；正确做法是
  **只在需要时重画整屏**，其余帧只画变化元素（或接受全屏重绘但把逻辑压到 30fps）。
- 帧率上限约 38fps（宿主 26ms 节拍）；`dt` 仍按 20ms 给。

## 3. 按键（四键）

```lua
while true do
  local k, e = input.pop()
  if k == nil then break end
  -- k: 0=SET 1=MODE 2=VOL- 3=VOL+
  -- e: 0=按下 1=抬起 2=单击 3=双击 4=长按结束
end
```

**产品约定（所有内置/生成应用必须遵守）：**

- **SET = 暂停 / 继续**（`e==0` 按下即响应，别等 `e==2`，手感更快）。
- **MODE = 退出应用**：调 `app.exit()`，不要自己画“退出”按钮。
  （宿主另有 SET 长按 3s 兜底退出，但应用不该依赖它。）
- **VOL- / VOL+ = 音量加减**：这两个键由系统全局处理音量，应用**不要**拿来做游戏操作；
  应用可以读事件用于显示音量提示，但不要拦截/改写行为。
- 其它按键不再用于游戏操控。面向触屏设计，键位只是辅助。

> 生成器注意：以前那套 “SET=左 / MODE=右 / VOL=上下” 已废弃，照抄会跟系统冲突。

## 4. 触摸

```lua
while true do
  local x, y, e = touch.pop()   -- e: 0=按下 1=移动 2=抬起
  if x == nil then break end
end
touch.down()   -- 当前是否有手指按在屏上
touch.count()  -- 队列剩余事件数
```

- 触摸坐标即屏幕坐标（0–799 / 0–479），MOVE 已过滤 <3px 抖动。
- 推荐交互：
  - 滑动：记录 DOWN 点，MOVE 累计位移；**超过 30–40px 就判定为滑动并立即响应**，
    不要等抬手（否则“不跟手”）。
  - 点按：只在 `UP` 且总位移 <12px 时算点击。
  - **不要**用“点屏幕”做暂停：会误触。暂停只走 SET。
- 游戏应尽量触摸优先：拖挡板、滑方向、点按钮，都直接吃 `DOWN/MOVE`。

## 5. 音效

```lua
sound.beep(freq, ms)   -- freq 60–4000 Hz，ms 建议 30–120（>120 会被截到 120）
```

- 队列深度 8，满了丢；两次调用至少间隔 50ms（内部限流）。
- 正在播 TTS / 音乐时音效自动静音（避免插进人声）；I2S 忙时直接丢，不阻塞。
- 建议：吃到东西/合并/击中砖块 = 45–70ms 高音；死亡/失败 = 300–450ms 低音；
  暂停 = 60ms 中音。**别每帧都响**。

## 6. 退出

```lua
app.exit()   -- MODE 键里调；退出后回主界面
```

## 7. 沙箱与限制

- 可用标准库：`base / table / string / math / utf8`。
- **禁止**：`io / os / package / debug / coroutine / require`、`loadstring` 之外的危险入口。
- Lua 堆上限 **256KB**（PSRAM）；源码上限 64KB，**生成建议 ≤8KB**（一次成功率最高的区间）。
- 每 20ms 一次 `on_tick`，没有独立定时器；要计时就用 `dt` 累加。
- 没有持久化存储、没有网络、没有文件、没有随机种子之外的系统信息。

## 8. 生成器的硬性 checklist（提交前自检）

1. 有 `on_tick(dt)`，且没有阻塞循环；
2. 每帧 `screen.begin()` … `screen.present()` 配对；
3. 只用本文列出的 API，签名逐字一致；
4. SET=暂停、MODE=`app.exit()`、VOL± 不参与玩法；
5. 触摸滑动 ≥30px 立即响应，点屏不暂停；
6. 图元 ≤128、文本 ≤40、单条 ≤127B；
7. 中文用 UTF-8，源码无 Markdown 围栏、无 BOM；
8. 画面里不写“按 SET 退出”这类说明文字（说明归 APPS 页/语音）；
9. 音效稀疏（≥50ms 间隔），不每帧响；
10. 800×480 内布局，四周留 ≥8px 安全边。

## 9. 参考模板（可直接改写）

```lua
-- 触摸小球：点哪去哪；SET 暂停；MODE 退出；吃分有音效
local bx, by = 400, 240
local score = 0
local paused = false
local acc = 1000        -- 首帧必须立即 present，别从 0 开始攒

function on_start()
  bx, by = 400, 240
  score, paused, acc = 0, false, 1000
end

local function draw()
  screen.begin()
  screen.rect(0, 0, 800, 480, 0x0E1119)
  screen.circle(bx, by, 26, 0x4CD07D)
  screen.text(24, 16, "SCORE " .. score, 20, 0xFFFFFF)
  if paused then
    screen.rect(300, 200, 200, 80, 0x1B2433)
    screen.text(352, 224, "PAUSED", 20, 0xFFD166)
  end
  screen.present()
end

function on_tick(dt)
  local px, py
  while true do
    local x, y, e = touch.pop()
    if x == nil then break end
    if e == 0 then px, py = x, y end
    if e == 1 and not paused then px, py = x, y end
  end
  if px and not paused then
    if math.abs(px - bx) > 3 or math.abs(py - by) > 3 then
      bx, by = px, py
      score = score + 1
      sound.beep(1000, 45)
    end
  end

  while true do
    local k, e = input.pop()
    if k == nil then break end
    if e == 0 then
      if k == 0 then
        paused = not paused
        sound.beep(760, 60)
      elseif k == 1 then
        app.exit()
      end
    end
  end

  acc = acc + dt
  if acc >= 26 then
    acc = 0
    draw()
  end
end
```

## 10. 可拓展的 Lua 能力（按价值排序，尚未实现）

1. **`storage.get(key)` / `storage.set(key, value)`** —— 最高分、设置、关卡进度；
   落在 `/littlefs/miniapp/<id>/data.json`，每 app 独立、限 4KB。这是“可玩性”提升最大的一项。
2. **`clock.now()` → {y,m,d,h,mi,s,wday}** —— 复用 `net_time_service`；做时钟/日程/倒计时显示。
3. **`screen.textw(text, size)`** —— 返回像素宽度，解决居中/右对齐（现在只能估）。
4. **`touch.swipe()` → dx, dy, dist** —— 引擎侧统一做手势判定，省掉每个应用重复的滑动代码。
5. **`sound.melody({seq})` / `sound.stop()`** —— 多音符旋律与立即停止，替代多次 beep 排队。
6. **`led.set(r,g,b)` / `led.breath(...)`** —— 复用 `led_service`；做“游戏中灯效”很出彩，但要和同步呼吸灯仲裁。
7. **`app.brightness(v)`** —— 调背光（0–100），做“夜间模式”。
8. **`screen.image(path,x,y,w,h)`** —— 从 `/littlefs/assets` 贴图（需要解码与缓存，成本较高，二期）。
9. **`log.print(...)`** —— 串口调试；生成阶段定位语法/逻辑问题最有用。
10. **`app.params`** —— 云端生成时带一组键值（如题目、颜色主题），同一份代码可复用。

不建议开放：`net.http`（安全与内存风险）、`io`（破坏沙箱）、任意 `require`。
