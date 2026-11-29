local t = 0
function on_start() end
function on_tick(dt)
  t = t + 1
  screen.begin()
  screen.rect(0,0,800,480,0x0E1119)
  screen.text(40,180,"DEPLOY PIPELINE OK",14,0x4CD07D)
  screen.text(40,220,string.format("session xz-s31-fc50  tick %d",t),14,0xFFFFFF)
  screen.present()
end