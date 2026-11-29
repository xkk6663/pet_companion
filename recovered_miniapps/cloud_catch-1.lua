-- 云端生成验证：CATCH 接住移动的方块
local W,H=800,480
local bx,by,bw,bh=400,240,80,80
local vx,vy=4,3
local score,over,paused=0,false,false
local acc=1000
function on_tick(dt)
  while true do
    local x,y,e=touch.pop()
    if x==nil then break end
    if e==0 and not over and not paused then
      if x>bx-40 and x<bx+bw+40 and y>by-40 and y<by+bh+40 then
        score=score+1; sound.beep(1300,50)
        vx=(math.random(2,5))*(math.random(0,1)==1 and 1 or -1)
        vy=(math.random(2,5))*(math.random(0,1)==1 and 1 or -1)
      end
    end
  end
  while true do
    local k,e=input.pop()
    if k==nil then break end
    if e==0 then
      if k==0 then paused=not paused; sound.beep(700,60)
      elseif k==1 then app.exit() end
    end
  end
  if not paused and not over then
    bx=bx+vx; by=by+vy
    if bx<0 or bx>W-bw then vx=-vx end
    if by<0 or by>H-bh then vy=-vy end
  end
  acc=acc+dt
  if acc>=33 then
    acc=0
    screen.begin()
    screen.rect(0,0,W,H,0x0B1220)
    screen.rect(bx,by,bw,bh,0x38BDF8)
    screen.text(24,18,"SCORE "..score,20,0xFFFFFF)
    if paused then screen.text(330,220,"PAUSED",20,0xFFD166) end
    screen.present()
  end
end
