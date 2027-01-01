-- Intro (0..38.5s): Dynamic centered title -> scale/glide yield -> 3 Contenders reveal
function eval(sys, p)
  local w, h = 1920, 1080
  local t = sys.time_sec

  -- Phase 1 (0 -> 17.6s): Hero title starts centered, yields slightly upward when 60s rule pops in
  local s_hero = anim.spring(math.max(0.0, t - 0.15), { mass = 1.0, stiffness = 220, damping = 22, from = 0.0, to = 1.0 })
  local a_p1 = anim.interpolate(t, { 0.0, 0.4 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
             * anim.interpolate(t, { 17.0, 17.8 }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })
  local yield_p1 = anim.interpolate(t, { 8.0, 9.0 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })
  local a_60 = anim.interpolate(t, { 8.6, 9.2 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
  local s_60 = anim.spring(math.max(0.0, t - 8.6), { mass = 1.0, stiffness = 260, damping = 22, from = 0.0, to = 1.0 })

  -- Phase 2 (17.6 -> 38.5s): "THE THREE CONTENDERS" starts HUGE centered (17.6..18.6s), then scales & glides up right before Card 1!
  local a_p2 = anim.interpolate(t, { 17.6, 18.1 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
  local yield_p2 = anim.interpolate(t, { 18.4, 19.3 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })

  local cards = {
    { at = 19.1, num = "01", host = "KENNY MALONE",  title = "S&P 500",          sub = "AI Investing Boom", col = "#38BDF8", ico = "assets/sp500.svg" },
    { at = 27.2, num = "02", host = "NICK FOUNTAIN", title = "Oil Prices",       sub = "Story of the Year", col = "#F59E0B", ico = "assets/oil_drop.svg" },
    { at = 31.4, num = "03", host = "WAILIN WONG",   title = "10-Year Treasury", sub = "Bond Market Yield", col = "#10B981", ico = "assets/treasury.svg" }
  }

  return canvas.render(w, h, function(c)
    if a_p1 > 0.005 then
      c:with_layer({ opacity = a_p1 }, function()
        local y_off = -58 * yield_p1
        local sc = (0.90 + 0.10 * s_hero) * (1.0 - 0.08 * yield_p1)
        c:with_transform({ y = y_off, scale = sc, anchor = { w * 0.5, 490 } }, function()
          local yr = "2026 ECONOMY"
          local ys = { font_size = 34, font_weight = 700, letter_spacing = 4.0, color = "#38BDF8" }
          local ym = text.measure(yr, ys)
          c:draw_text(yr, (w - ym.width) * 0.5, 360, ys)

          local h1 = "INDICATOR OF THE YEAR"
          local s1 = { font_size = 122, font_weight = 800, letter_spacing = -2.5, color = "#F8FAFC" }
          local m1 = text.measure(h1, s1)
          c:draw_text(h1, (w - m1.width) * 0.5, 514, s1)

          local cn = "2026 年度核心经济指标 · 三强辩论"
          local sc_t = { font_size = 44, font_weight = 600, color = "#94A3B8" }
          local mc = text.measure(cn, sc_t)
          c:draw_text(cn, (w - mc.width) * 0.5, 594, sc_t)
        end)

        if a_60 > 0.005 then
          c:with_transform({ y = (1.0 - s_60) * 36 }, function()
            c:with_layer({ opacity = a_60 }, function()
              local rule = "60 SECONDS ON THE CLOCK · EACH HOST"
              local rs = { font_size = 30, font_weight = 700, letter_spacing = 2.0, color = "#FBBF24" }
              local rm = text.measure(rule, rs)
              local pw = rm.width + 64
              c:draw_rrect({ x = (w - pw) * 0.5, y = 636, w = pw, h = 64 }, 32, {
                fill = "#2B1E08", stroke = "#F59E0B", stroke_width = 1.8
              })
              c:draw_text(rule, (w - rm.width) * 0.5, 668 + rm.baseline_centered, rs)
            end)
          end)
        end
      end)
    end

    if a_p2 > 0.005 then
      c:with_layer({ opacity = a_p2 }, function()
        -- Dynamic centered title -> shrinks & glides up before cards appear
        local hdr_y = 500 - 278 * yield_p2
        local hdr_sc = 1.48 - 0.48 * yield_p2
        c:with_transform({ scale = hdr_sc, anchor = { w * 0.5, hdr_y } }, function()
          local hdr = "THE THREE CONTENDERS"
          local hs = { font_size = 64, font_weight = 800, letter_spacing = 1.5, color = "#F8FAFC" }
          local hm = text.measure(hdr, hs)
          c:draw_text(hdr, (w - hm.width) * 0.5, hdr_y, hs)
        end)

        local cw = 490
        local gap = 45
        local x0 = (w - (cw * 3 + gap * 2)) * 0.5
        for i, cd in ipairs(cards) do
          local dt = math.max(0.0, t - cd.at)
          local sc = anim.spring(dt, { mass = 1.0, stiffness = 240, damping = 20, from = 0.0, to = 1.0 })
          local ac = anim.interpolate(t, { cd.at, cd.at + 0.35 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
          local cx = x0 + (i - 1) * (cw + gap)
          if ac > 0.005 then
            c:with_transform({ y = (1.0 - sc) * 68, scale = 0.92 + 0.08 * sc, anchor = { cx + cw * 0.5, 520 } }, function()
              c:with_layer({ opacity = ac }, function()
                c:draw_rrect({ x = cx, y = 300, w = cw, h = 440 }, 26, {
                  fill = "#0D1528", opacity = 0.96, stroke = cd.col, stroke_width = 2.2
                })
                c:draw_text(cd.num, cx + 38, 376, { font_size = 44, font_weight = 800, color = cd.col })
                -- Top-right glowing semantic icon medallion
                c:draw_rrect({ x = cx + cw - 116, y = 330, w = 78, h = 78 }, 20, {
                  fill = "#081020", stroke = cd.col, stroke_width = 1.6,
                  shadow = { dx = 0, dy = 0, blur = 14, color = cd.col }
                })
                c:draw_svg_asset(cd.ico, { x = cx + cw - 103, y = 343, w = 52, h = 52 })
                c:draw_text(cd.host, cx + 38, 434, { font_size = 24, font_weight = 700, letter_spacing = 2.0, color = "#94A3B8" })
                c:draw_text(cd.title, cx + 38, 536, { font_size = 54, font_weight = 800, color = "#F8FAFC" })
                c:draw_text(cd.sub, cx + 38, 600, { font_size = 32, font_weight = 500, color = cd.col })
                c:draw_rrect({ x = cx + 38, y = 682, w = cw - 76, h = 6 }, 3, { fill = cd.col, opacity = 0.85 })
              end)
            end)
          end
        end
      end)
    end
  end)
end
