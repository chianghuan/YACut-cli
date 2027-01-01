-- Round 3: 10-Year Treasury Yield (Wailin Wong, 65.5s local; bell at t=4.0s)
-- Upgraded: Title starts HUGE & CENTERED (0..19.5s), then smoothly SCALES DOWN & GLIDES UPWARD right before the 4 borrower cards enter at 21.0s!
-- Same dynamic yield in Beat 3 before driver pills enter!
function eval(sys, p)
  local w, h = 1920, 1080
  local t = sys.time_sec

  local rem = math.max(0.0, math.min(60.0, 60.0 - math.max(0.0, t - 4.0)))
  local show_clock = anim.interpolate(t, { 3.4, 4.0 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })

  -- Beat 1 (0 -> 31.6s): Title HUGE centered -> dynamically scales & glides up at t=19.6..20.8s right before borrower cards!
  local a1 = anim.interpolate(t, { 0.0, 0.5 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
           * anim.interpolate(t, { 31.0, 31.8 }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })
  local s1 = anim.spring(math.max(0.0, t - 4.0), { mass = 1.0, stiffness = 220, damping = 22, from = 0.0, to = 1.0 })
  local y1_yield = anim.interpolate(t, { 19.6, 20.8 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })

  -- Beat 2 (31.6 -> 46.6s): Exact spoken threshold > 5% in 2026
  local a2 = anim.interpolate(t, { 31.6, 32.2 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
           * anim.interpolate(t, { 46.0, 46.8 }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })
  local s2 = anim.spring(math.max(0.0, t - 31.8), { mass = 1.0, stiffness = 240, damping = 22, from = 0.0, to = 1.0 })

  -- Beat 3 (46.6 -> 65.5s): Centered title -> yields up -> 4 driver pills spring in
  local a3 = anim.interpolate(t, { 46.6, 47.2 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
  local y3_yield = anim.interpolate(t, { 48.0, 49.0 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })

  return canvas.render(w, h, function(c)
    if show_clock > 0.01 then
      c:with_layer({ opacity = show_clock }, function()
        local clk = string.format("00:%02d", math.ceil(rem))
        local cs = { font_size = 32, font_weight = 800, letter_spacing = 2.0, color = (rem <= 10) and "#FB7185" or "#34D399" }
        local cm = text.measure(clk, cs)
        local pw = cm.width + 56
        c:draw_rrect({ x = (w - pw) * 0.5, y = 104, w = pw, h = 50 }, 25, {
          fill = "#06251D", stroke = (rem <= 10) and "#FB7185" or "#10B981", stroke_width = 1.6
        })
        c:draw_text(clk, (w - cm.width) * 0.5, 129 + cm.baseline_centered, cs)
      end)
    end

    -- BEAT 1: HUGE CENTERED TITLE -> Dynamic Scale & Glide Upward -> 4 Spoken Borrowers
    if a1 > 0.005 then
      c:with_layer({ opacity = a1 }, function()
        local title_cy = 500 - 208 * y1_yield
        local title_sc = (0.90 + 0.10 * s1) * (1.28 - 0.34 * y1_yield)
        c:with_transform({ y = title_cy - 500, scale = title_sc, anchor = { w * 0.5, 500 } }, function()
          -- Glowing emerald Treasury Bank hero medallion (fades out cleanly as title yields up so it never touches the countdown pill)
          local hero_ico_a = 1.0 - y1_yield
          if hero_ico_a > 0.01 then
            c:with_layer({ opacity = hero_ico_a }, function()
              c:draw_rrect({ x = w * 0.5 - 48, y = 266, w = 96, h = 96 }, 24, {
                fill = "#06251D", stroke = "#34D399", stroke_width = 2.0,
                shadow = { dx = 0, dy = 0, blur = 22, color = "#10B981" }
              })
              c:draw_svg_asset("assets/treasury_bank.svg", { x = w * 0.5 - 32, y = 282, w = 64, h = 64 })
            end)
          end

          local tag = "WAILIN WONG · ROUND 3"
          local ts = { font_size = 28, font_weight = 700, letter_spacing = 3.0, color = "#34D399" }
          local tm = text.measure(tag, ts)
          c:draw_text(tag, (w - tm.width) * 0.5, 408, ts)

          local h1 = "10-YEAR TREASURY YIELD"
          local s1t = { font_size = 96, font_weight = 800, letter_spacing = -2.0, color = "#F8FAFC" }
          local m1 = text.measure(h1, s1t)
          c:draw_text(h1, (w - m1.width) * 0.5, 514, s1t)

          local sub = "THE GLOBAL COST OF BORROWING · 全球借贷成本锚"
          local ss = { font_size = 36, font_weight = 600, color = "#34D399" }
          local sm = text.measure(sub, ss)
          c:draw_text(sub, (w - sm.width) * 0.5, 582, ss)
        end)

        local borrowers = {
          { at = 21.0, title = "US Government",       sub = "美国联邦政府", col = "#34D399", ico = "assets/us_gov.svg" },
          { at = 26.8, title = "Foreign Governments", sub = "各国主权借贷", col = "#38BDF8", ico = "assets/foreign_gov.svg" },
          { at = 28.0, title = "AI Companies",        sub = "AI 巨头融资",  col = "#818CF8", ico = "assets/ai_com.svg" },
          { at = 29.2, title = "Homeowners",          sub = "居民住房按揭", col = "#FBBF24", ico = "assets/homeowner.svg" }
        }
        local bw = 360
        local gap = (1560 - bw * 4) / 3
        for i, b in ipairs(borrowers) do
          local ab = anim.interpolate(t, { b.at, b.at + 0.35 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
          local sb = anim.spring(math.max(0.0, t - b.at), { mass = 1.0, stiffness = 240, damping = 20, from = 0.0, to = 1.0 })
          local bx = 180 + (i - 1) * (bw + gap)
          if ab > 0.005 then
            c:with_transform({ y = (1.0 - sb) * 56 }, function()
              c:with_layer({ opacity = ab }, function()
                c:draw_rrect({ x = bx, y = 448, w = bw, h = 256 }, 22, {
                  fill = "#0D1528", opacity = 0.96, stroke = b.col, stroke_width = 2.0
                })
                c:draw_rrect({ x = bx + 28, y = 474, w = 64, h = 64 }, 16, {
                  fill = "#081020", stroke = b.col, stroke_width = 1.5,
                  shadow = { dx = 0, dy = 0, blur = 12, color = b.col }
                })
                c:draw_svg_asset(b.ico, { x = bx + 38, y = 484, w = 44, h = 44 })
                c:draw_text(b.title, bx + 28, 598, { font_size = 31, font_weight = 800, color = "#F8FAFC" })
                c:draw_text(b.sub, bx + 28, 650, { font_size = 26, font_weight = 500, color = b.col })
              end)
            end)
          end
        end
      end)
    end

    -- BEAT 2: Exact Spoken Threshold > 5% in 2026 (High-Tech Yield Breakout Curve + Laser Threshold)
    if a2 > 0.005 then
      local rise_u = anim.interpolate(t, { 32.0, 34.8 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })
      local pulse = 0.5 + 0.5 * math.sin(t * 4.8)
      c:with_layer({ opacity = a2 }, function()
        c:with_transform({ scale = 0.92 + 0.08 * s2, anchor = { w * 0.5, 490 } }, function()
          local lbl = "2026 · 10-YEAR TREASURY YIELD CROSSED"
          local ls = { font_size = 30, font_weight = 700, letter_spacing = 3.0, color = "#94A3B8" }
          local lm = text.measure(lbl, ls)
          c:draw_text(lbl, (w - lm.width) * 0.5, 224, ls)

          -- Glass terminal chart card
          local px, py, pw, ph = 220, 264, 1480, 492
          local pbg = canvas.linear_gradient(px, py, px, py + ph, {
            { 0.0, { 0.025, 0.062, 0.082, 0.88 } },
            { 1.0, { 0.014, 0.032, 0.052, 0.94 } }
          })
          c:draw_rrect({ x = px, y = py, w = pw, h = ph }, 24, {
            fill = pbg, stroke = "#1E3A3A", stroke_width = 1.4
          })
          local spec = canvas.linear_gradient(px + 90, py, px + pw - 90, py, {
            { 0.0, { 0.1, 0.9, 0.6, 0.0 } },
            { 0.5, { 0.2, 0.95, 0.7, 0.55 } },
            { 1.0, { 0.1, 0.9, 0.6, 0.0 } }
          })
          c:draw_line(px + 90, py + 1, px + pw - 90, py + 1, { stroke = spec, stroke_width = 1.6 })

          -- Chart plotting area inside glass card
          local cx1, cx2 = px + 110, px + pw - 70
          local cy_top, cy_bot = py + 72, py + ph - 66
          local thresh_y = cy_top + 66 -- 5.0% breakout line

          -- Horizontal Y-axis gridlines
          for i, yv in ipairs({ thresh_y, thresh_y + 92, thresh_y + 184, cy_bot }) do
            local is_th = (i == 1)
            c:draw_line(cx1, yv, cx2, yv, {
              stroke = is_th and "#FBBF24" or "#334155",
              stroke_width = is_th and 2.0 or 1.0,
              opacity = is_th and 0.88 or 0.35,
              stroke_dasharray = is_th and { 8, 6 } or { 3, 6 }
            })
          end
          c:draw_text("5.0%", px + 34, thresh_y + 7, { font_size = 22, font_weight = 800, color = "#FBBF24" })
          c:draw_text("LOW", px + 36, cy_bot + 5, { font_size = 18, font_weight = 700, letter_spacing = 1.2, color = "#64748B" })

          -- Floating 5% THRESHOLD pill positioned cleanly left of the breakout dot
          c:draw_rrect({ x = cx2 - 390, y = thresh_y - 38, w = 196, h = 28 }, 14, {
            fill = "#241905", stroke = "#FBBF24", stroke_width = 1.2
          })
          c:draw_text("5% THRESHOLD", cx2 - 370, thresh_y - 18, { font_size = 16, font_weight = 800, letter_spacing = 1.4, color = "#FDE68A" })

          -- Smooth rising breakout curve crossing above 5.0% in 2026
          local cw = cx2 - cx1
          local curve_d = string.format(
            "M %.1f %.1f C %.1f %.1f %.1f %.1f %.1f %.1f C %.1f %.1f %.1f %.1f %.1f %.1f",
            cx1, cy_bot - 24,
            cx1 + cw * 0.25, cy_bot - 52,
            cx1 + cw * 0.45, thresh_y + 130,
            cx1 + cw * 0.62, thresh_y + 72,
            cx1 + cw * 0.78, thresh_y + 20,
            cx1 + cw * 0.88, thresh_y - 6,
            cx1 + cw * 0.96, thresh_y - 34
          )
          local curve_path = canvas.path(curve_d)
          local tip_x, tip_y = curve_path:pos_tan(math.max(0.005, rise_u))

          -- Area fill under curve (clipped smoothly to tip_x)
          c:with_clip({ x = cx1, y = py, w = math.max(1.0, tip_x - cx1), h = ph }, function()
            local area_d = curve_d .. string.format(" L %.1f %.1f L %.1f %.1f Z", cx1 + cw * 0.96, cy_bot, cx1, cy_bot)
            local area_grad = canvas.linear_gradient(cx1, thresh_y - 40, cx1, cy_bot, {
              { 0.0, { 0.06, 0.85, 0.58, 0.36 } },
              { 0.6, { 0.04, 0.62, 0.48, 0.14 } },
              { 1.0, { 0.02, 0.40, 0.35, 0.0 } }
            })
            c:draw_path(area_d, { fill = area_grad })
          end)

          -- Glowing neon emerald curve with hairline trim growth
          c:draw_path(curve_path, {
            stroke = "#34D399",
            stroke_width = 5.0,
            stroke_linecap = "round",
            trim = { start = 0.0, ["end"] = math.max(0.005, rise_u) },
            shadow = { dx = 0, dy = 0, blur = 18, color = "#10B981" }
          })

          -- Pulsing live breakout beacon dot at curve tip
          local tip_glow = canvas.radial_gradient(tip_x, tip_y, 38 + 10 * pulse, {
            { 0.0, { 0.25, 1.0, 0.72, 0.55 } },
            { 1.0, { 0.25, 1.0, 0.72, 0.0 } }
          })
          c:draw_circle(tip_x, tip_y, 44, { fill = tip_glow })
          c:draw_circle(tip_x, tip_y, 8.5, { fill = "#A7F3D0", stroke = "#047857", stroke_width = 2.5 })

          -- Giant crisp HUD KPI readout + Treasury Bank icon medallion below the 5.0% line
          local num = string.format("> %.1f%%", 5.0 * rise_u)
          c:draw_rrect({ x = cx1 + 26, y = thresh_y + 44, w = 88, h = 88 }, 20, {
            fill = "#07261E", stroke = "#34D399", stroke_width = 1.6,
            shadow = { dx = 0, dy = 0, blur = 18, color = "#10B981" }
          })
          c:draw_svg_asset("assets/treasury_bank.svg", { x = cx1 + 40, y = thresh_y + 58, w = 60, h = 60 })
          c:draw_text(num, cx1 + 134, thresh_y + 140, {
            font_size = 138, font_weight = 800, letter_spacing = -4.0, color = "#34D399",
            shadow = { dx = 0, dy = 0, blur = 26, color = "#059669" }
          })
          c:draw_text("2026 BREAKOUT · 突破 5% 关键阈值", cx1 + 28, thresh_y + 188, {
            font_size = 24, font_weight = 700, letter_spacing = 1.6, color = "#A7F3D0"
          })

          -- Bottom quote below chart card
          local sub = "“Rarely happened since the start of this century”"
          local ss = { font_size = 36, font_weight = 500, color = "#E2E8F0" }
          local sm = text.measure(sub, ss)
          c:draw_text(sub, (w - sm.width) * 0.5, 814, ss)
        end)
      end)
    end

    -- BEAT 3: Centered Title -> Yields Upward -> 4 Spoken Macro Drivers
    if a3 > 0.005 then
      c:with_layer({ opacity = a3 }, function()
        local ty = 480 - 170 * y3_yield
        local tsc = 1.24 - 0.24 * y3_yield
        c:with_transform({ scale = tsc, anchor = { w * 0.5, ty } }, function()
          local h3 = "A NEW ERA OF MORE EXPENSIVE MONEY"
          local s3 = { font_size = 72, font_weight = 800, color = "#F8FAFC" }
          local m3 = text.measure(h3, s3)
          c:draw_text(h3, (w - m3.width) * 0.5, ty, s3)
        end)

        local pills_a = anim.interpolate(t, { 48.8, 49.4 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
        if pills_a > 0.005 then
          c:with_layer({ opacity = pills_a }, function()
            local drivers = {
              { txt = "Geopolitics · 地缘政治", col = "#F59E0B" },
              { txt = "Oil Prices · 原油价格",  col = "#FBBF24" },
              { txt = "Inflation · 通胀压力",   col = "#FB7185" },
              { txt = "Deficit · 财政赤字担忧", col = "#34D399" }
            }
            local spacing = 28
            local tw = 0
            local ws = {}
            for i, d in ipairs(drivers) do
              local m = text.measure(d.txt, { font_size = 28, font_weight = 700 })
              ws[i] = m.width + 52
              tw = tw + ws[i] + (i > 1 and spacing or 0)
            end
            local cx = (w - tw) * 0.5
            for i, d in ipairs(drivers) do
              local st = { font_size = 28, font_weight = 700, color = d.col }
              local m = text.measure(d.txt, st)
              c:draw_rrect({ x = cx, y = 416, w = ws[i], h = 64 }, 32, {
                fill = "#0D1528", opacity = 0.95, stroke = d.col, stroke_width = 1.8
              })
              c:draw_text(d.txt, cx + 26, 448 + m.baseline_centered, st)
              cx = cx + ws[i] + spacing
            end

            local foot = "Personal Loans  ↔  US Treasury Debt  ·  人人必须重新审视债务成本"
            local fs = { font_size = 38, font_weight = 600, color = "#34D399" }
            local fm = text.measure(foot, fs)
            c:draw_text(foot, (w - fm.width) * 0.5, 584, fs)
          end)
        end
      end)
    end
  end)
end
