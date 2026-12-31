local function clamp(x, lo, hi)
  if x < lo then return lo end
  if x > hi then return hi end
  return x
end

function eval(sys, p)
  local w = 1280.0
  local h = 16.0
  local progress = clamp(sys.progress or 0.0, 0.0, 1.0)
  local fill_col = p.fill_color or { 0.22, 0.74, 0.97, 1.0 }
  local track_col = p.track_color or { 1.0, 1.0, 1.0, 0.22 }
  local r = clamp(p.radius or 8.0, 0.0, h * 0.5)

  return canvas.render(w, h, function(c)
    -- Background track
    c:draw_rrect({ x = 0, y = 0, w = w, h = h }, r, { fill = track_col })

    -- Active progress fill
    local fill_w = w * progress
    if fill_w > 0.5 then
      local fill_r = math.min(r, fill_w * 0.5)
      c:draw_rrect({ x = 0, y = 0, w = fill_w, h = h }, fill_r, { fill = fill_col })
    end
  end)
end
