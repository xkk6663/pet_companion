-- breakout.lua  打砖块
-- 操作：触摸拖动挡板；SET=暂停/继续 MODE=退出；球掉光 3 条命后点屏重开
local BW, BH, GAP = 66, 18, 6
local COLS, ROWS = 10, 4
local BX, BY = 47, 62

local paddle, ball, bricks, left, lives, dead, cleared, acc, paused

local function reset_ball()
    ball = { x = 400, y = 250, dx = (math.random(0, 1) == 0) and -4 or 4, dy = 4 }
    paddle = { x = 345, y = 420, w = 110, h = 14 }
end

local function reset()
    left = 3
    dead = false
    cleared = false
    paused = false
    acc = 0
    bricks = {}
    for r = 1, ROWS do
        bricks[r] = {}
        for c = 1, COLS do
            bricks[r][c] = true
        end
    end
    reset_ball()
end

local function count_bricks()
    local n = 0
    for r = 1, ROWS do
        for c = 1, COLS do
            if bricks[r][c] then n = n + 1 end
        end
    end
    return n
end

local function on_key()
    while true do
        local k, e = input.pop()
        if k == nil then break end
        if e ~= 0 then goto next end
        if k == 1 then                       -- MODE：退出小应用
            app.exit()
            goto next
        end
        if k == 0 then                       -- SET：暂停 / 继续（失败时重开）
            if dead then
                reset()
            else
                paused = not paused
                sound.beep(760, 60)
            end
        end
        ::next::
    end

    -- 触摸：手指落点直接决定挡板中心（按住拖动也有效）
    while true do
        local x, y, te = touch.pop()
        if x == nil then break end
        if te == 2 and dead then reset() return end
        if (te == 0 or te == 1) and not dead and not cleared and not paused then
            paddle.x = x - paddle.w / 2
        end
    end

    if paddle.x < 20 then paddle.x = 20 end
    if paddle.x > 780 - paddle.w then paddle.x = 780 - paddle.w end
end

local function physics()
    ball.x = ball.x + ball.dx
    ball.y = ball.y + ball.dy
    if ball.x < 14 then ball.x = 14 ball.dx = -ball.dx end
    if ball.x > 786 then ball.x = 786 ball.dx = -ball.dx end
    if ball.y < 44 then ball.y = 44 ball.dy = -ball.dy end

    -- 挡板反弹
    if ball.y > paddle.y - 8 and ball.y < paddle.y + paddle.h and
       ball.x > paddle.x and ball.x < paddle.x + paddle.w and ball.dy > 0 then
        ball.dy = -ball.dy
        local off = (ball.x - (paddle.x + paddle.w / 2)) / (paddle.w / 2)
        ball.dx = off * 6
        if math.abs(ball.dx) < 1.5 then ball.dx = (off >= 0) and 1.5 or -1.5 end
        ball.y = paddle.y - 9
        sound.beep(650, 60)
    end

    -- 砖块
    for r = 1, ROWS do
        for c = 1, COLS do
            if bricks[r][c] then
                local bx = BX + (c - 1) * (BW + GAP)
                local by = BY + (r - 1) * (BH + 8)
                if ball.x > bx - 6 and ball.x < bx + BW + 6 and
                   ball.y > by - 6 and ball.y < by + BH + 6 then
                    bricks[r][c] = false
                    ball.dy = -ball.dy
                    sound.beep(1350, 45)
                end
            end
        end
    end

    if ball.y > 470 then
        left = left - 1
        if left <= 0 then
            dead = true
            sound.beep(180, 450)
        else
            sound.beep(300, 220)
            reset_ball()
        end
    end
    if count_bricks() == 0 and not cleared then
        cleared = true
        sound.beep(1500, 300)
    end
end

local function brick_color(r)
    if r == 1 then return 0xFF6B6B end
    if r == 2 then return 0xFFC857 end
    if r == 3 then return 0x4CD07D end
    return 0x4C8DFF
end

function on_start()
    reset()
end

function on_tick(dt)
    on_key()
    if cleared then
        -- 通关画面停住，等 SET/MODE
    elseif dead then
        -- 死亡画面停住，等点屏重开
    elseif paused then
        -- 暂停：物理停摆，画面照常显示
    else
        acc = acc + dt
        while acc >= 26 do
            acc = acc - 26
            physics()
        end
    end

    screen.begin()
    screen.rect(0, 0, 800, 480, 0x0E1119)
    screen.line(14, 44, 786, 44, 0x2A3345, 2)

    for r = 1, ROWS do
        for c = 1, COLS do
            if bricks[r][c] then
                screen.rect(BX + (c - 1) * (BW + GAP), BY + (r - 1) * (BH + 8), BW, BH, brick_color(r))
            end
        end
    end

    screen.rect(paddle.x, paddle.y, paddle.w, paddle.h, 0x4C8DFF)
    screen.circle(math.floor(ball.x), math.floor(ball.y), 7, 0xFFFFFF)

    screen.text(20, 16, string.format("BREAKOUT  LIFE %d  LEFT %d", left, count_bricks()), 14, 0xFFFFFF)
    if cleared then
        screen.text(280, 220, "CLEARED!", 20, 0x4CD07D)
    elseif dead then
        screen.text(300, 220, "GAME OVER", 20, 0xFF8A8A)
    elseif paused then
        screen.text(320, 220, "PAUSED", 20, 0xFFD166)
    else
    end
    screen.present()
end
