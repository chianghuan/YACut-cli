function eval(sys, p)
  local w = sys.width or 1920.0
  local h = sys.height or 1080.0
  local progress = sys.progress or 0.0

  local col_a = p.color_a or { 0.08, 0.14, 0.34, 1.0 }
  local col_b = p.color_b or { 0.55, 0.16, 0.48, 1.0 }
  local base_angle = p.angle or 45.0
  local drift = p.drift or 15.0

  local angle_deg = base_angle + math.sin(progress * math.pi * 2.0) * drift
  local rad = math.rad(angle_deg)
  local dx = math.cos(rad)
  local dy = math.sin(rad)

  local cx = w * 0.5
  local cy = h * 0.5
  local half_span = 0.5 * (math.abs(dx) * w + math.abs(dy) * h)
  local x0 = cx - dx * half_span
  local y0 = cy - dy * half_span
  local x1 = cx + dx * half_span
  local y1 = cy + dy * half_span

  local grad = canvas.linear_gradient(x0, y0, x1, y1, {
    { 0.0, col_a },
    { 1.0, col_b },
  })

  return canvas.render(function(c)
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { shader = grad })
  end)
end
