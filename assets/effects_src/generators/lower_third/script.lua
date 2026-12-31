local function clamp(x, lo, hi)
  if x < lo then return lo end
  if x > hi then return hi end
  return x
end

function eval(sys, p)
  local t = sys.time_sec or 0.0
  local dur = sys.duration_sec or 3.0

  local spring = anim.spring({ mass = 1.0, stiffness = 210, damping = 20 })
  local enter = anim.timeline(t, {
    { at = { 0.0, 0.65 }, from = 0.0, to = 1.0, easing = spring },
  })

  local exit_alpha = 1.0
  if dur > 0.8 then
    local fade_start = math.max(0.65, dur - 0.35)
    if t > fade_start then
      exit_alpha = clamp(1.0 - (t - fade_start) / 0.35, 0.0, 1.0)
    end
  end

  local opacity = clamp(enter, 0.0, 1.0) * exit_alpha
  local slide_x = (1.0 - enter) * -36.0
  local bar_scale = clamp(anim.timeline(t, {
    { at = { 0.0, 0.45 }, from = 0.0, to = 1.0, easing = spring },
  }), 0.0, 1.0)

  local title_str = tostring(p.title or "Speaker Name")
  local subtitle_str = tostring(p.subtitle or "Role & Organization")
  local accent_col = p.accent_color or { 0.22, 0.74, 0.97, 1.0 }
  local bg_col = p.bg_color or { 0.06, 0.09, 0.16, 0.88 }

  local title_lines = text.break_lines(title_str, 460, { font_size = 24, font_weight = 700 })
  local sub_lines = text.break_lines(subtitle_str, 460, { font_size = 15, font_weight = 500 })

  local title_text = (#title_lines.lines > 0) and title_lines.lines[1].text or title_str
  local sub_text = (#sub_lines.lines > 0) and sub_lines.lines[1].text or subtitle_str

  return canvas.render(520, 110, function(c)
    c:with_layer({ opacity = opacity }, function()
      c:with_transform({ x = slide_x, y = 0 }, function()
        -- Background card
        c:draw_rrect({ x = 8, y = 10, w = 504, h = 90 }, 12, { fill = bg_col })

        -- Vertical accent bar
        local bar_h = math.max(1.0, 62.0 * bar_scale)
        local bar_y = 24.0 + (62.0 - bar_h) * 0.5
        c:draw_rrect({ x = 22, y = bar_y, w = 6, h = bar_h }, 3, { fill = accent_col })

        -- Title & subtitle
        c:draw_text(title_text, 44, 24, {
          fill = "#F8FAFC",
          font_size = 24,
          font_weight = 700,
          origin = "top_left",
        })
        c:draw_text(sub_text, 44, 58, {
          fill = "#CBD5E1",
          font_size = 15,
          font_weight = 500,
          origin = "top_left",
        })
      end)
    end)
  end)
end
