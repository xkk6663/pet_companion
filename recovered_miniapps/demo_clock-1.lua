local t = 0

function on_start()
    screen.begin()
    screen.rect(0, 0, 800, 480, 0x0B1020)
    screen.text(24, 24, "BOOTING MINIAPP", 14, 0xFFFFFF)
    screen.present()
end

function on_tick(dt)
    t = t + 1
    screen.begin()
    screen.rect(0, 0, 800, 480, 0x0B1020)
    screen.rect(0, 0, 800, 64, 0x1E2A44)
    screen.text(24, 24, "LUA MINIAPP RUNNING", 14, 0xFFFFFF)
    local w = (t * 9) % 760
    screen.rect(40, 110, 760, 28, 0x22304A)
    screen.rect(40, 110, w, 28, 0x4CD07D)
    screen.circle(400, 270, 90, 0x4C8DFF)
    screen.arc(400, 270, 110, 0, 300, 0xFFC857, 3)
    screen.line(40, 400, 760, 400, 0x8899AA, 2)
    screen.text(40, 420, string.format("tick %d", t), 14, 0xFFFFFF)
    screen.present()
end
