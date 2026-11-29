-- 云端一句话生成验证：打地鼠（按 pet-miniapp-lua 规范）
local W, H = 800, 480
local holes = { {200,150}, {400,150}, {600,150}, {200,330}, {400,330}, {600,330} }
local cur, hit_t, score, paused, over = 0, 0, 0, false, false
local left, acc = 45, 1000

local function next_mole()
  cur = math.random(1, #holes)
  hit_t = 0
end

local function draw()
  screen.begin()
  for i = 1, #holes do
    local hx, hy = holes[i][1], holes[i][2]
    screen.circle(hx, hy, 52, 0x1E293B)
    if i == cur and not over then
      screen.circle(hx, hy, 40, 0xF59E0B)
      screen.circle(hx - 12, hy - 10, 7, 0xFFFFFF)
    end
  end
  screen.text(24, 18, "SCORE " .. score, 20, 0xFFFFFF)
  screen.text(660, 18, "TIME " .. math.floor(left), 20, 0xFFD166)
  if paused then screen.text(330, 210, "PAUSED", 20, 0xFFD166) end
  if over then screen.text(300, 210, "GAME OVER", 20, 0xFF6B6B) end
  screen.present()
end

function on_start()
  score, paused, over, left, acc = 0, false, false, 45, 1000
  next_mole()
end

function on_tick(dt)
  while true do
    local x, y, e = touch.pop()
    if x == nil then break end
    if e == 0 and not paused and not over then
      local hx, hy = holes[cur][1], holes[cur][2]
      local dx, dy = x - hx, y - hy
      if dx * dx + dy * dy <= 60 * 60 then
        score = score + 1
        sound.beep(1300, 45)
        next_mole()
      end
    end
  end
  while true do
    local k, e = input.pop()
    if k == nil then break end
    if e == 0 then
      if k == 0 and not over then paused = not paused; sound.beep(700, 60)
      elseif k == 1 then app.exit() end
    end
  end
  if not paused and not over then
    left = left - dt / 1000
    hit_t = hit_t + dt
    if hit_t > 1200 then next_mole() end
    if left <= 0 then left = 0; over = true; sound.beep(200, 400) end
  end
  acc = acc + dt
  if acc >= 33 then acc = 0; draw() end
end
