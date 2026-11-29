-- g2048.lua  2048（全触摸操作）
-- 操作：滑动合并 点屏暂停/继续 SET 暂停/继续 MODE 退出；无路可走时滑动/点屏重开
local N, TILE, GAP, BX, BY = 4, 88, 10, 199, 30

local g, score, best, over, won, paused
local tx0, ty0, swipe_lock

local COLORS = {
    [0]    = 0x1B2230,
    [2]    = 0x2E3A4E,
    [4]    = 0x3A4E6B,
    [8]    = 0x4A6B8A,
    [16]   = 0x5A88A8,
    [32]   = 0x3F8FA8,
    [64]   = 0x2FA890,
    [128]  = 0xE0A030,
    [256]  = 0xE68A2E,
    [512]  = 0xE06A2E,
    [1024] = 0xD84A4A,
    [2048] = 0xB43AC8,
}

local function new_tile()
    local free = {}
    for y = 1, N do
        for x = 1, N do
            if g[y][x] == 0 then free[#free + 1] = { x = x, y = y } end
        end
    end
    if #free == 0 then return false end
    local p = free[math.random(1, #free)]
    g[p.y][p.x] = math.random(1, 10) == 1 and 4 or 2
    return true
end

local function reset()
    g = {}
    for y = 1, N do
        g[y] = { 0, 0, 0, 0 }
    end
    score = 0
    over = false
    won = false
    paused = false
    new_tile()
    new_tile()
end

local function merge_line(cells)
    local out = {}
    for i = 1, #cells do
        if cells[i] ~= 0 then out[#out + 1] = cells[i] end
    end
    local i = 1
    while i < #out do
        if out[i] == out[i + 1] then
            out[i] = out[i] * 2
            score = score + out[i]
            if out[i] >= 2048 and not won then won = true sound.beep(1600, 350) end
            table.remove(out, i + 1)
        end
        i = i + 1
    end
    while #out < #cells do out[#out + 1] = 0 end
    return out
end

local function slide(dx, dy)
    local moved = false
    for i = 1, N do
        local cells = {}
        for j = 1, N do
            local x, y
            if dx ~= 0 then x, y = j, i else x, y = i, j end
            cells[j] = g[y][x]
        end
        if dx > 0 or dy > 0 then
            local r = {}
            for j = #cells, 1, -1 do r[#r + 1] = cells[j] end
            cells = r
        end
        local nc = merge_line(cells)
        if dx > 0 or dy > 0 then
            local r = {}
            for j = #nc, 1, -1 do r[#r + 1] = nc[j] end
            nc = r
        end
        for j = 1, N do
            local x, y
            if dx ~= 0 then x, y = j, i else x, y = i, j end
            if g[y][x] ~= nc[j] then moved = true end
            g[y][x] = nc[j]
        end
    end
    if moved then new_tile() sound.beep(1000, 45) end
end

local function can_move()
    for y = 1, N do
        for x = 1, N do
            if g[y][x] == 0 then return true end
            if x < N and g[y][x] == g[y][x + 1] then return true end
            if y < N and g[y][x] == g[y + 1][x] then return true end
        end
    end
    return false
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
        if k == 0 then                       -- SET：暂停 / 继续（无路可走时重开）
            if over then
                reset()
            else
                paused = not paused
                sound.beep(760, 60)
            end
        end
        ::next::
    end

    -- 触摸：划出 30px 立刻合并（跟手）；一次拖动只走一步（swipe_lock），
    -- 抬起时若几乎没位移 = 点屏（无路可走时重开）。
    while true do
        local x, y, te = touch.pop()
        if x == nil then break end
        if te == 0 then
            tx0, ty0 = x, y
            swipe_lock = false
        elseif te == 1 and tx0 and not swipe_lock then
            local dx, dy = x - tx0, y - ty0
            if not paused and (math.abs(dx) >= 30 or math.abs(dy) >= 30) then
                swipe_lock = true
                if over then
                    reset()
                elseif math.abs(dx) > math.abs(dy) then
                    if dx > 0 then slide(1, 0) else slide(-1, 0) end
                else
                    if dy > 0 then slide(0, 1) else slide(0, -1) end
                end
                if not can_move() then over = true sound.beep(180, 400) end
            end
        elseif te == 2 and tx0 then
            if over then
                reset()
            end
            tx0, ty0 = nil, nil
            swipe_lock = false
        end
    end
end

local function tile_color(v)
    return COLORS[v] or 0x8A2BE2
end

function on_start()
    reset()
end

function on_tick(dt)
    on_key()

    screen.begin()
    screen.rect(0, 0, 800, 480, 0x0E1119)
    screen.rect(BX - GAP, BY - GAP, N * TILE + (N + 1) * GAP, N * TILE + (N + 1) * GAP, 0x141A26)

    for y = 1, N do
        for x = 1, N do
            local px = BX + (x - 1) * (TILE + GAP)
            local py = BY + (y - 1) * (TILE + GAP)
            local v = g[y][x]
            screen.rect(px, py, TILE, TILE, tile_color(v))
            if v ~= 0 then
                screen.text(px + 10, py + 30, tostring(v), v >= 128 and 14 or 20, 0xFFFFFF)
            end
        end
    end

    screen.text(36, 6, string.format("2048  SCORE %d", score), 14, 0xFFFFFF)
    if won then
        screen.text(300, 446, "2048 REACHED!", 20, 0xFFD166)
    elseif over then
        screen.text(330, 446, "GAME OVER", 20, 0xFF8A8A)
    elseif paused then
        screen.text(340, 446, "PAUSED", 20, 0xFFD166)
    else
    end
    screen.present()
end
