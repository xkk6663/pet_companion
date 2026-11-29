-- tap_target.lua  「打点」示例：触摸优先 / SET 暂停 / MODE 退出 / 命中音效
-- 这张表是"生成规范"的参考实现：无操作说明文字，只有 HUD（SCORE / TIME / PAUSED / GAME OVER）

local W, H = 800, 480
local tx, ty, tr = 400, 260, 40
local score, remain, paused, over = 0, 30, false, false
local acc = 1000   -- 首帧必须 present：开局就让第一 tick 画一帧
local tick_acc = 0
local last = 0

local function reset()
    score, remain, paused, over = 0, 30, false, false
    acc, tick_acc, last = 1000, 0, 0   -- 首帧必须 present：让第一 tick 立刻画
    tx, ty = math.random(90, W - 90), math.random(110, H - 110)
end

function on_start()  -- 必须是全局，运行时按全局名调用
    reset()
end

local function hit_test(x, y)
    local dx, dy = x - tx, y - ty
    return dx * dx + dy * dy <= tr * tr
end

local function draw()
    screen.begin()
    screen.rect(0, 0, W, H, 0x0E1119)
    -- 目标
    screen.circle(tx, ty, tr + 6, 0x1B3A2B)
    screen.circle(tx, ty, tr, 0x37D67A)
    screen.circle(tx - 10, ty - 12, 10, 0x9CFFC4)
    -- HUD
    screen.text(24, 18, "SCORE " .. score, 20, 0xFFFFFF)
    screen.text(640, 18, "TIME " .. remain, 20, 0xFFD166)
    if paused then
        screen.rect(280, 196, 240, 88, 0x1B2433)
        screen.text(348, 222, "PAUSED", 20, 0xFFD166)
    end
    if over then
        screen.rect(200, 170, 400, 150, 0x1B2433)
        screen.text(300, 196, "GAME OVER", 20, 0xFF6B6B)
        screen.text(330, 236, "SCORE " .. score, 40, 0xFFFFFF)
    end
    screen.present()
end

function on_tick(dt)
    acc = acc + dt

    -- 触摸：DOWN 即判定（跟手），不做点屏暂停
    while true do
        local x, y, e = touch.pop()
        if x == nil then break end
        if e == 0 then
            if over then
                reset()
            elseif not paused and hit_test(x, y) then
                score = score + 1
                sound.beep(1250, 55)
                tx, ty = math.random(90, W - 90), math.random(110, H - 110)
            end
        end
    end

    -- 按键：SET=暂停  MODE=退出（VOL± 留给系统音量）
    while true do
        local k, e = input.pop()
        if k == nil then break end
        if e == 0 then
            if k == 0 and not over then
                paused = not paused
                sound.beep(760, 60)
            elseif k == 1 then
                app.exit()
            end
        end
    end

    if not paused and not over then
        remain = remain - dt / 1000
        if remain <= 0 then
            remain = 0
            over = true
            sound.beep(180, 420)
        end
    end

    -- 33fps 刷新，留出 CPU 给输入
    if acc >= 33 then
        acc = 0
        draw()
    end
end
