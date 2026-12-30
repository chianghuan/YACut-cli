function eval(sys, p)
  local t = sys.time_sec
  local enter_scale = anim.timeline(t, {
    { at = { 0.0, 0.55 }, from = 0.0, to = 1.0, easing = anim.spring{ mass = 1.0, stiffness = 220, damping = 18 } }
  })
  local wrapped = text.break_lines(p.title or "Metrics", 396, { font_size = 20, font_weight = 700 })
  local header_h = #wrapped.lines * 24 + 18

  local bars = {}
  local items = p.items or {}
  local count = #items
  if count < 1 then count = 1 end
  local chart_top = header_h + 14
  local chart_h = math.max(40, 210 - chart_top)
  local slot_w = 380.0 / count
  local bar_w = math.max(16.0, slot_w * 0.58)

  for i = 1, #items do
    local item = items[i]
    local val = math.max(0.0, math.min(100.0, tonumber(item.val) or 0.0))
    local h = (val / 100.0) * chart_h * math.max(0.0, math.min(1.2, enter_scale))
    local bx = 30.0 + (i - 1) * slot_w + (slot_w - bar_w) * 0.5
    local by = chart_top + (chart_h - h)
    bars[#bars + 1] = string.format(
      '<rect x="%.1f" y="%.1f" width="%.1f" height="%.1f" rx="6" fill="#38BDF8"/>',
      bx, by, bar_w, math.max(1.0, h)
    )
  end

  local title_svg = {}
  for i = 1, #wrapped.lines do
    local ly = 28 + (i - 1) * 24
    title_svg[#title_svg + 1] = string.format(
      '<text x="22" y="%d" fill="#F8FAFC" font-size="20" font-weight="700">%s</text>',
      ly, svg.escape(wrapped.lines[i].text)
    )
  end

  local xml = string.format([[
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 440 240" width="440" height="240">
      <rect x="2" y="2" width="436" height="236" rx="16" fill="#0F172AE6" stroke="#38BDF8" stroke-width="2"/>
      %s
      %s
    </svg>
  ]], table.concat(title_svg, "\n"), table.concat(bars, "\n"))

  return svg.render(xml)
end
