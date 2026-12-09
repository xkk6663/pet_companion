-- probe.lua  输入探针（自检用）
-- 屏幕上实时显示最近一次按键 / 触点事件与累计计数，
-- 用来验证"按键→Lua"和"触摸→Lua"两条链路是否真的通。

local KEY_NAMES = { [0] = "SET", [1] = "MODE", [2] = "VOL-", [3] = "VOL+" }
local EVT_NAMES = { [0] = "DOWN", [1] = "UP", [2] = "CLICK", [3] = "DBL", [4] = "LONG-END" }
local T_NAMES = { [0] = "DOWN", [1] = "MOVE", [2] = "UP" }

local k_id, k_evt, k_cnt = -1, -1, 0
local t_x, t_y, t_evt, t_cnt = -1, -1, -1, 0
local tick_n = 0

function on_start()
    k_id, k_evt, k_cnt = -1, -1, 0
    t_x, t_y, t_evt, t_cnt = -1, -1, -1, 0
end

function on_tick(dt)
    tick_n = tick_n + 1

    -- 按键：把队列里的全取出来，只记最后一个
    while true do
        local k, e = input.pop()
        if k == nil then break end
        if k == 1 and e == 0 then app.exit() end   -- MODE：统一的退出键
        k_id, k_evt = k, e
        k_cnt = k_cnt + 1
    end

    -- 触点：同样全取，记最后一个
    while true do
        local x, y, e = touch.pop()
        if x == nil then break end
        t_x, t_y, t_evt = x, y, e
        t_cnt = t_cnt + 1
    end

    screen.begin()
    screen.rect(0, 0, 800, 480, 0x101018)

    screen.text(24, 16, "INPUT PROBE", 20, 0x7FE7FF)

    local kn = KEY_NAMES[k_id] or "-"
    local ke = EVT_NAMES[k_evt] or "-"
    screen.text(24, 80, string.format("KEY   %s  %s   n=%d", kn, ke, k_cnt), 20,
                k_cnt > 0 and 0x9CFF9C or 0x667080)

    local tn = T_NAMES[t_evt] or "-"
    if t_x >= 0 then
        screen.text(24, 130, string.format("TOUCH %d,%d  %s   n=%d", t_x, t_y, tn, t_cnt), 20,
                    0xFFD166)
    else
        screen.text(24, 130, "TOUCH -  (点一下屏幕)", 20, 0x667080)
    end

    if tick_n % 20 == 0 then
        screen.text(24, 190, string.format("TICK %d", tick_n), 14, 0x505A70)
    end

    -- 触点十字光标
    if t_x >= 0 then
        screen.line(t_x - 18, t_y, t_x + 18, t_y, 0xFF6B6B, 2)
        screen.line(t_x, t_y - 18, t_x, t_y + 18, 0xFF6B6B, 2)
        screen.circle(t_x, t_y, 8, 0xFF6B6B)
    end

    screen.text(20, 446, "按键与触摸都会刷新这一屏 长按 SET 三秒退出", 14, 0x7A8CA6)
    screen.present()
end
