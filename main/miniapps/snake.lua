-- snake.lua  贪吃蛇（四键转向）
-- 键位：SET=左  MODE=右  VOL-=下  VOL+=上；死亡后按任意键重开
-- ★ 全屏版：28×16 格 × 28px = 784×448，棋盘外扩到 800×480（顶部留 HUD 行）
local COLS, ROWS, CELL, BX, BY = 28, 16, 28, 8, 28

local snake, dir, ndir, food, score, dead, acc, name
local paused, tx0, ty0, swipe_lock

local function spawn_food()
    local ok = false
    local x, y
    while not ok do
        x = math.random(1, COLS)
        y = math.random(1, ROWS)
        ok = true
        for i = 1, #snake do
            if snake[i].x == x and snake[i].y == y then ok = false break end
        end
    end
    food = { x = x, y = y }
end

local function reset()
    snake = { { x = 12, y = 8 }, { x = 11, y = 8 }, { x = 10, y = 8 } }
    dir = { x = 1, y = 0 }
    ndir = dir
    score = 0
    dead = false
    paused = false
    swipe_lock = false
    acc = 0
    tx0, ty0 = nil, nil
    name = "SNAKE"
    spawn_food()
end

local function turn(nx, ny)
    if nx == -dir.x and ny == -dir.y then return end
    ndir = { x = nx, y = ny }
end

local function on_key()
    while true do
        local k, e = input.pop()
        if k == nil then break end
        if e ~= 0 then goto next end          -- 只认按下（不双击延迟）
        if dead then reset() return end
        if k == 0 then                         -- SET：暂停 / 继续
            paused = not paused
            sound.beep(760, 60)
        elseif k == 1 then                     -- MODE：退出小应用
            app.exit()
        end
        ::next::
    end

    -- 触摸：滑出 40px 立刻转向（跟手）；滑过就不算点屏，避免误暂停。
    while true do
        local x, y, te = touch.pop()
        if x == nil then break end
        if te == 0 then
            tx0, ty0 = x, y
            swipe_lock = false
        elseif te == 1 and tx0 then
            local dx, dy = x - tx0, y - ty0
            if dead then
                -- 死亡画面等抬起再重开，避免误触
            elseif math.abs(dx) >= 40 or math.abs(dy) >= 40 then
                if math.abs(dx) > math.abs(dy) then
                    if dx > 0 then turn(1, 0) else turn(-1, 0) end
                else
                    if dy > 0 then turn(0, 1) else turn(0, -1) end
                end
                swipe_lock = true
                tx0, ty0 = x, y
            end
        elseif te == 2 and tx0 then
            -- 抬起：只有死亡画面才重开；暂停一律走 SET，避免滑动被误判成"点屏"
            if dead then
                reset()
            end
            tx0, ty0 = nil, nil
            swipe_lock = false
        end
    end
end

local function advance()
    dir = ndir
    local hx = snake[1].x + dir.x
    local hy = snake[1].y + dir.y
    if hx < 1 or hx > COLS or hy < 1 or hy > ROWS then dead = true sound.beep(180, 420) return end
    for i = 1, #snake - 1 do
        if snake[i].x == hx and snake[i].y == hy then dead = true sound.beep(180, 420) return end
    end
    table.insert(snake, 1, { x = hx, y = hy })
    if hx == food.x and hy == food.y then
        score = score + 1
        sound.beep(1250, 70)
        spawn_food()
    else
        table.remove(snake)
    end
end

function on_start()
    reset()
end

function on_tick(dt)
    on_key()
    if not dead and not paused then
        acc = acc + dt
        if acc >= 170 then acc = 0 advance() end
    end

    screen.begin()
    screen.rect(0, 0, 800, 480, 0x0E1119)
    screen.rect(BX - 4, BY - 4, COLS * CELL + 8, ROWS * CELL + 8, 0x1A2130)
    local f = ((food.x - 1) * CELL) + BX
    local g = ((food.y - 1) * CELL) + BY
    screen.circle(f + 14, g + 14, 10, 0xFF6B6B)

    for i = 1, #snake do
        local s = snake[i]
        local px = ((s.x - 1) * CELL) + BX
        local py = ((s.y - 1) * CELL) + BY
        screen.rect(px + 1, py + 1, CELL - 2, CELL - 2, i == 1 and 0xB7FFD9 or 0x3BE08E)
    end

    screen.text(36, 4, string.format("%s  SCORE %d  LEN %d", name, score, #snake), 14, 0xFFFFFF)
    if dead then
        screen.text(340, 226, "GAME OVER", 20, 0xFF8A8A)
    elseif paused then
        screen.text(340, 226, "PAUSED", 20, 0xFFD166)
    else
    end
    screen.present()
end
