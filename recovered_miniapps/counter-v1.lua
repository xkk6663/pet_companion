local n = 0
local acc = 0
local need = true

local segs = {
  ["0"]="abcdef", ["1"]="bc", ["2"]="abged", ["3"]="abgcd",
  ["4"]="fgbc", ["5"]="afgcd", ["6"]="afgecd", ["7"]="abc",
  ["8"]="abcdefg", ["9"]="abcdfg"
}

local function da(x,y,c) screen.rect(x+6,y,32,10,c) end
local function db(x,y,c) screen.rect(x+44,y+6,10,40,c) end
local function dc(x,y,c) screen.rect(x+44,y+54,10,40,c) end
local function dd(x,y,c) screen.rect(x+6,y+94,32,10,c) end
local function de(x,y,c) screen.rect(x,y+54,10,40,c) end
local function df(x,y,c) screen.rect(x,y+6,10,40,c) end
local function dg(x,y,c) screen.rect(x+6,y+47,32,10,c) end

local OFF = 0x161c21
local ON = 0x4fc3f7

local function digit(x,y,ch)
  local on = segs[ch] or ""
  local function has(k) return string.find(on,k,1,true) ~= nil end
  da(x,y,OFF) db(x,y,OFF) dc(x,y,OFF) dd(x,y,OFF)
  de(x,y,OFF) df(x,y,OFF) dg(x,y,OFF)
  if has("a") then da(x,y,ON) end
  if has("b") then db(x,y,ON) end
  if has("c") then dc(x,y,ON) end
  if has("d") then dd(x,y,ON) end
  if has("e") then de(x,y,ON) end
  if has("f") then df(x,y,ON) end
  if has("g") then dg(x,y,ON) end
end

local function draw()
  screen.begin()
  screen.rect(0,0,800,480,0x0d1012)
  screen.text(378,52,"计数",20,0xe8edf2)
  screen.line(268,110,532,110,0x1f272e,1)
  local s = tostring(n)
  if n > 9999 then s = "9999" end
  local len = string.len(s)
  local x = 400 - (len*54 + (len-1)*16)/2
  for i=1,len do
    digit(x + (i-1)*70, 180, string.sub(s,i,i))
  end
  screen.text(322,404,"SET 加一  MODE 清零",20,0x6d7680)
  screen.present()
end

function on_start()
  draw()
end

function on_tick(dt_ms)
  acc = acc + dt_ms
  if need or acc >= 250 then
    acc = 0
    need = false
    draw()
  end
end

function on_button_click(name)
  if name == "set" then
    n = n + 1
    need = true
  elseif name == "mode" then
    n = 0
    need = true
  end
end