function eval(sys, p)
  local w, h = sys.width, sys.height
  local t = sys.time_sec

  -- Smooth accent shift by segment: Intro (0-38.5) -> Oil Amber (38.5-99.5) -> S&P Cyan (99.5-171.5) -> Treasury Emerald (171.5-237) -> Finale
  local oil = anim.interpolate(t, { 37.5, 39.5, 98.5, 100.5 }, { 0.0, 1.0, 1.0, 0.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })
  local sp  = anim.interpolate(t, { 98.5, 100.5, 170.5, 172.5 }, { 0.0, 1.0, 1.0, 0.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })
  local tr  = anim.interpolate(t, { 170.5, 172.5, 236.0, 238.0 }, { 0.0, 1.0, 1.0, 0.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })

  -- Continuous organic breathing waves (dual harmonics so it always feels alive)
  local breath1 = 0.5 + 0.5 * math.sin(t * 1.65)
  local breath2 = 0.5 + 0.5 * math.cos(t * 1.15 + 0.8)

  local r1 = 0.06 + 0.26 * oil + 0.00 * sp + 0.00 * tr
  local g1 = 0.15 + 0.05 * oil + 0.11 * sp + 0.16 * tr
  local b1 = 0.32 - 0.18 * oil + 0.15 * sp - 0.04 * tr

  return canvas.render(w, h, function(c)
    local bg = canvas.linear_gradient(0, 0, w, h, {
      { 0.0, "#050811" },
      { 0.55, "#0B1222" },
      { 1.0, "#0F172A" }
    })
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { fill = bg })

    -- Breathing primary radial glow (radius + alpha pulse)
    local gx1 = w * (0.24 + 0.07 * math.sin(t * 0.35))
    local gy1 = h * (0.28 + 0.06 * math.cos(t * 0.28))
    local rad1 = w * (0.44 + 0.07 * breath1)
    local a1 = 0.26 + 0.18 * breath1
    local glow1 = canvas.radial_gradient(gx1, gy1, rad1, {
      { 0.0, { r1, g1, b1, a1 } },
      { 1.0, { r1, g1, b1, 0.0 } }
    })
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { fill = glow1 })

    -- Breathing secondary counter-glow
    local gx2 = w * (0.78 + 0.06 * math.cos(t * 0.30))
    local gy2 = h * (0.74 + 0.06 * math.sin(t * 0.26))
    local rad2 = w * (0.40 + 0.07 * breath2)
    local a2 = 0.20 + 0.15 * breath2
    local glow2 = canvas.radial_gradient(gx2, gy2, rad2, {
      { 0.0, { 0.10 + 0.08 * oil, 0.13 + 0.08 * tr, 0.38, a2 } },
      { 1.0, { 0.10, 0.13, 0.38, 0.0 } }
    })
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { fill = glow2 })

    -- Slow diagonal ambient light sweep across the backdrop
    local sweep_x = ((t * 140.0) % (w + 900)) - 450
    local sweep = canvas.linear_gradient(sweep_x - 260, 0, sweep_x + 260, h * 0.5, {
      { 0.0, { r1, g1, b1, 0.0 } },
      { 0.5, { r1 + 0.10, g1 + 0.10, b1 + 0.10, 0.07 + 0.04 * breath1 } },
      { 1.0, { r1, g1, b1, 0.0 } }
    })
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { fill = sweep })

    -- Subtle breathing financial chart grid (80px)
    local gs = { stroke = "#94A3B8", stroke_width = 1.0, opacity = 0.032 + 0.020 * breath1 }
    for x = 80, w - 1, 80 do c:draw_line(x, 0, x, h, gs) end
    for y = 80, h - 1, 80 do c:draw_line(0, y, w, y, gs) end
  end)
end
