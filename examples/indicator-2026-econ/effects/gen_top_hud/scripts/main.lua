local SEGMENTS = {
  { s = 0.0,   e = 38.5,  tag = "INTRO · 2026 INDICATOR", col = "#94A3B8" },
  { s = 38.5,  e = 99.5,  tag = "ROUND 1 · OIL PRICES",   col = "#F59E0B" },
  { s = 99.5,  e = 171.5, tag = "ROUND 2 · S&P 500",      col = "#38BDF8" },
  { s = 171.5, e = 237.0, tag = "ROUND 3 · 10Y TREASURY", col = "#10B981" },
  { s = 237.0, e = 254.6, tag = "FINAL VOTE · 3 PICKS",   col = "#818CF8" }
}

function eval(sys, p)
  local w, h = 1920, 1080
  local t = sys.time_sec
  local prog = math.max(0.0, math.min(1.0, sys.progress))

  local cur = SEGMENTS[1]
  for i = 1, #SEGMENTS do
    if t >= SEGMENTS[i].s and t < SEGMENTS[i].e then
      cur = SEGMENTS[i]
      break
    elseif t >= SEGMENTS[#SEGMENTS].s then
      cur = SEGMENTS[#SEGMENTS]
    end
  end

  local fade_out = anim.interpolate(t, { 253.2, 254.6 }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })

  return canvas.render(w, h, function(c)
    c:with_layer({ opacity = fade_out }, function()
      -- Top slim 5px progress bar
      c:draw_rect({ x = 0, y = 0, w = w, h = 5 }, { fill = "#1E293B", opacity = 0.75 })
      c:draw_rect({ x = 0, y = 0, w = math.max(0.5, w * prog), h = 5 }, { fill = cur.col })

      -- Top-left show mark
      c:draw_text("THE INDICATOR", 80, 60, {
        font_size = 28, font_weight = 800, letter_spacing = 2.0, color = "#E2E8F0", opacity = 0.88
      })
      c:draw_text("·  PLANET MONEY  ·  2026 DATA DEBATE", 336, 58, {
        font_size = 22, font_weight = 600, letter_spacing = 1.8, color = "#64748B"
      })

      -- Top-right auto-measured round pill
      local st = { font_size = 24, font_weight = 700, letter_spacing = 1.5, color = cur.col }
      local m = text.measure(cur.tag, st)
      local pw = m.width + 48
      local px = w - 80 - pw
      c:draw_rrect({ x = px, y = 28, w = pw, h = 44 }, 22, {
        fill = "#0B1222", opacity = 0.88, stroke = cur.col, stroke_width = 1.4
      })
      c:draw_text(cur.tag, px + 24, 50 + m.baseline_centered, st)
    end)
  end)
end
