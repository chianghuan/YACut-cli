-- Round 1: Oil Prices (Nick Fountain, 61.0s local; bell at t=4.8s)
-- Upgraded: Diverging animated comparison (Fuel Prices SURGE UP ↑ vs Consumer Sentiment PLUNGES > -10% ↓) + Dynamic title yield!
function eval(sys, p)
  local w, h = 1920, 1080
  local t = sys.time_sec

  local rem = math.max(0.0, math.min(60.0, 60.0 - math.max(0.0, t - 4.8)))
  local show_clock = anim.interpolate(t, { 4.2, 4.8 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })

  -- Beat 1 (0 -> 16.0s): OIL PRICES centered hero
  local a1 = anim.interpolate(t, { 0.0, 0.5 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
           * anim.interpolate(t, { 15.4, 16.2 }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })
  local s1 = anim.spring(math.max(0.0, t - 4.8), { mass = 1.0, stiffness = 240, damping = 22, from = 0.0, to = 1.0 })

  -- Beat 2 (16.0 -> 27.2s): Animated Diverging Comparison: Fuel Spike ↑ vs Consumer Sentiment > -10% ↓
  local a2 = anim.interpolate(t, { 16.0, 16.6 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
           * anim.interpolate(t, { 26.6, 27.4 }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })
  local y2_title = anim.interpolate(t, { 16.8, 17.7 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })
  local surge_u = anim.interpolate(t, { 17.6, 20.2 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
  local drop_u  = anim.interpolate(t, { 18.0, 20.8 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })

  -- Beat 3 (27.2 -> 44.6s): Dynamic Title Yield -> Downstream Ripple Chain
  local a3 = anim.interpolate(t, { 27.2, 27.8 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
           * anim.interpolate(t, { 44.0, 44.8 }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })
  local y3_title = anim.interpolate(t, { 28.4, 29.4 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })

  -- Beat 4 (44.6 -> 61.0s): Exit Polls / Oil-Slicked Blue Wave
  local a4 = anim.interpolate(t, { 44.6, 45.2 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })

  return canvas.render(w, h, function(c)
    if show_clock > 0.01 then
      c:with_layer({ opacity = show_clock }, function()
        local clk = string.format("00:%02d", math.ceil(rem))
        local cs = { font_size = 32, font_weight = 800, letter_spacing = 2.0, color = (rem <= 10) and "#FB7185" or "#FBBF24" }
        local cm = text.measure(clk, cs)
        local pw = cm.width + 56
        c:draw_rrect({ x = (w - pw) * 0.5, y = 104, w = pw, h = 50 }, 25, {
          fill = "#1A1206", stroke = (rem <= 10) and "#FB7185" or "#F59E0B", stroke_width = 1.6
        })
        c:draw_text(clk, (w - cm.width) * 0.5, 129 + cm.baseline_centered, cs)
      end)
    end

    -- BEAT 1: OIL PRICES Hero
    if a1 > 0.005 then
      c:with_layer({ opacity = a1 }, function()
        c:with_transform({ scale = 0.90 + 0.10 * s1, anchor = { w * 0.5, 480 } }, function()
          -- Glowing amber oil drop hero medallion above Round 1 title
          c:draw_rrect({ x = w * 0.5 - 50, y = 202, w = 100, h = 100 }, 26, {
            fill = "#1F1405", stroke = "#F59E0B", stroke_width = 2.0,
            shadow = { dx = 0, dy = 0, blur = 24, color = "#F59E0B" }
          })
          c:draw_svg_asset("assets/oil_drop.svg", { x = w * 0.5 - 34, y = 218, w = 68, h = 68 })

          local tag = "NICK FOUNTAIN · ROUND 1"
          local ts = { font_size = 30, font_weight = 700, letter_spacing = 3.0, color = "#F59E0B" }
          local tm = text.measure(tag, ts)
          c:draw_text(tag, (w - tm.width) * 0.5, 350, ts)

          local h1 = "OIL PRICES"
          local s1t = { font_size = 168, font_weight = 800, letter_spacing = -3.0, color = "#F8FAFC" }
          local m1 = text.measure(h1, s1t)
          c:draw_text(h1, (w - m1.width) * 0.5, 516, s1t)

          local sub = "“Our entire economy is downstream from oil prices.”"
          local subs = { font_size = 40, font_weight = 500, color = "#FCD34D" }
          local subm = text.measure(sub, subs)
          c:draw_text(sub, (w - subm.width) * 0.5, 606, subs)
        end)
      end)
    end

    -- BEAT 2: Diverging Animated Comparison (Fuel Spike ↑ vs Consumer Sentiment > -10% ↓)
    if a2 > 0.005 then
      c:with_layer({ opacity = a2 }, function()
        -- Title starts large centered, then yields upward cleanly
        local ty = 480 - 250 * y2_title
        local tsc = 1.35 - 0.35 * y2_title
        c:with_transform({ scale = tsc, anchor = { w * 0.5, ty } }, function()
          local hdr = "FUEL SPIKE  vs.  CONSUMER SENTIMENT"
          local hs = { font_size = 54, font_weight = 800, letter_spacing = 1.0, color = "#F8FAFC" }
          local hm = text.measure(hdr, hs)
          c:draw_text(hdr, (w - hm.width) * 0.5, ty, hs)
        end)

        local chart_a = anim.interpolate(t, { 17.4, 18.0 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
        if chart_a > 0.005 then
          c:with_layer({ opacity = chart_a }, function()
            -- Sleek glass telemetry terminal frame (compact height so it never touches bottom subtitles)
            local px, py, pw, ph = 200, 256, 1520, 520
            local panel_bg = canvas.linear_gradient(px, py, px, py + ph, {
              { 0.0, { 0.035, 0.055, 0.11, 0.84 } },
              { 1.0, { 0.020, 0.032, 0.07, 0.90 } }
            })
            c:draw_rrect({ x = px, y = py, w = pw, h = ph }, 24, {
              fill = panel_bg, stroke = "#334155", stroke_width = 1.2, opacity = 0.95
            })
            -- Top specular glass hairline
            local spec = canvas.linear_gradient(px + 80, py, px + pw - 80, py, {
              { 0.0, { 0.3, 0.5, 0.8, 0.0 } },
              { 0.5, { 0.6, 0.8, 1.0, 0.45 } },
              { 1.0, { 0.3, 0.5, 0.8, 0.0 } }
            })
            c:draw_line(px + 80, py + 1, px + pw - 80, py + 1, { stroke = spec, stroke_width = 1.5 })

            -- Corner precision reticles
            local rc = { stroke = "#64748B", stroke_width = 1.6, opacity = 0.6 }
            c:draw_line(px + 18, py + 18, px + 34, py + 18, rc)
            c:draw_line(px + 18, py + 18, px + 18, py + 34, rc)
            c:draw_line(px + pw - 18, py + 18, px + pw - 34, py + 18, rc)
            c:draw_line(px + pw - 18, py + 18, px + pw - 18, py + 34, rc)

            -- Precision horizontal gridlines & scale ticks
            local base_y = 516
            local gx1, gx2 = px + 110, px + pw - 60
            for _, off in ipairs({ -160, -80, 80, 160 }) do
              c:draw_line(gx1, base_y + off, gx2, base_y + off, {
                stroke = "#475569", stroke_width = 1.0, opacity = 0.24, stroke_dasharray = { 4, 6 }
              })
            end
            c:draw_text("+HIGH", px + 26, base_y - 154, { font_size = 18, font_weight = 700, letter_spacing = 1.2, color = "#64748B" })
            c:draw_text("0.0%", px + 34, base_y + 6, { font_size = 20, font_weight = 800, letter_spacing = 1.2, color = "#94A3B8" })
            c:draw_text("-5%", px + 44, base_y + 86, { font_size = 18, font_weight = 700, letter_spacing = 1.2, color = "#64748B" })
            c:draw_text("-10%", px + 34, base_y + 166, { font_size = 18, font_weight = 700, letter_spacing = 1.2, color = "#FB7185" })

            -- Glowing zero baseline
            c:draw_line(gx1, base_y, gx2, base_y, { stroke = "#94A3B8", stroke_width = 1.6, opacity = 0.72 })

            -- Ambient pulse
            local pulse = 0.5 + 0.5 * math.sin(t * 4.2)

            -- LEFT CHANNEL: Fuel Prices SURGING UP ↑
            local lx, bw = 490, 240
            local up_h = math.max(1.0, 168.0 * surge_u)
            local up_glow = canvas.radial_gradient(lx + bw * 0.5, base_y - up_h * 0.65, 190, {
              { 0.0, { 0.98, 0.68, 0.10, 0.24 + 0.08 * pulse } },
              { 1.0, { 0.98, 0.68, 0.10, 0.0 } }
            })
            c:draw_circle(lx + bw * 0.5, base_y - up_h * 0.65, 190, { fill = up_glow })

            local up_grad = canvas.linear_gradient(lx, base_y - up_h, lx, base_y, {
              { 0.0, { 1.00, 0.78, 0.20, 0.92 } },
              { 0.55, { 0.92, 0.52, 0.06, 0.52 } },
              { 1.0, { 0.75, 0.30, 0.02, 0.12 } }
            })
            c:draw_rrect({ x = lx, y = base_y - up_h, w = bw, h = up_h }, 12, {
              fill = up_grad, stroke = "#FBBF24", stroke_width = 1.4, opacity = 0.95
            })
            local seg_y = base_y - 20
            while seg_y > base_y - up_h + 12 do
              c:draw_line(lx + 12, seg_y, lx + bw - 12, seg_y, { stroke = "#FEF3C7", stroke_width = 1.0, opacity = 0.18 })
              seg_y = seg_y - 20
            end
            c:draw_rrect({ x = lx - 4, y = base_y - up_h - 3, w = bw + 8, h = 6 }, 3, {
              fill = "#FDE68A", shadow = { dx = 0, dy = 0, blur = 18, color = "#F59E0B" }
            })

            local up_lbl = "SPIKE ↑"
            local uls = { font_size = 50, font_weight = 800, letter_spacing = 1.5, color = "#FDE68A" }
            local ulm = text.measure(up_lbl, uls)
            c:draw_text(up_lbl, lx + (bw - ulm.width) * 0.5, base_y - up_h - 22, uls)

            local l_cap = "FUEL PRICES · 燃料价格飙升"
            local lcs = { font_size = 28, font_weight = 700, color = "#F8FAFC" }
            local lcm = text.measure(l_cap, lcs)
            local l_ico = 42
            local l_tot = l_ico + 14 + lcm.width
            local l_sx = lx + (bw - l_tot) * 0.5
            c:draw_rrect({ x = l_sx, y = base_y + 18, w = l_ico, h = l_ico }, 11, {
              fill = "#241905", stroke = "#F59E0B", stroke_width = 1.4
            })
            c:draw_svg_asset("assets/fuel_pump.svg", { x = l_sx + 6, y = base_y + 24, w = l_ico - 12, h = l_ico - 12 })
            c:draw_text(l_cap, l_sx + l_ico + 14, base_y + 49, lcs)

            -- Center divider
            c:draw_line(w * 0.5, py + 36, w * 0.5, py + ph - 36, {
              stroke = "#334155", stroke_width = 1.2, opacity = 0.55, stroke_dasharray = { 3, 6 }
            })

            -- RIGHT CHANNEL: Consumer Sentiment PLUNGING DOWN ↓ (> -10%)
            local rx = 1190
            local dn_h = math.max(1.0, 154.0 * drop_u)
            local dn_glow = canvas.radial_gradient(rx + bw * 0.5, base_y + dn_h * 0.65, 190, {
              { 0.0, { 0.96, 0.22, 0.40, 0.24 + 0.08 * pulse } },
              { 1.0, { 0.96, 0.22, 0.40, 0.0 } }
            })
            c:draw_circle(rx + bw * 0.5, base_y + dn_h * 0.65, 190, { fill = dn_glow })

            local dn_grad = canvas.linear_gradient(rx, base_y, rx, base_y + dn_h, {
              { 0.0, { 0.78, 0.08, 0.26, 0.14 } },
              { 0.50, { 0.92, 0.18, 0.36, 0.54 } },
              { 1.0, { 1.00, 0.42, 0.54, 0.94 } }
            })
            c:draw_rrect({ x = rx, y = base_y, w = bw, h = dn_h }, 12, {
              fill = dn_grad, stroke = "#FB7185", stroke_width = 1.4, opacity = 0.95
            })
            local dseg_y = base_y + 20
            while dseg_y < base_y + dn_h - 12 do
              c:draw_line(rx + 12, dseg_y, rx + bw - 12, dseg_y, { stroke = "#FFE4E6", stroke_width = 1.0, opacity = 0.18 })
              dseg_y = dseg_y + 20
            end
            c:draw_rrect({ x = rx - 4, y = base_y + dn_h - 3, w = bw + 8, h = 6 }, 3, {
              fill = "#FECDD3", shadow = { dx = 0, dy = 0, blur = 18, color = "#F43F5E" }
            })

            local dn_val = string.format("> -%.0f%% ↓", 10.0 * drop_u)
            local dvs = { font_size = 56, font_weight = 800, letter_spacing = -1.5, color = "#FDA4AF" }
            local dvm = text.measure(dn_val, dvs)
            c:draw_text(dn_val, rx + (bw - dvm.width) * 0.5, base_y + dn_h + 62, dvs)

            local r_cap = "CONSUMER SENTIMENT · 消费者信心暴跌"
            local rcs = { font_size = 28, font_weight = 700, color = "#F8FAFC" }
            local rcm = text.measure(r_cap, rcs)
            local r_ico = 42
            local r_tot = r_ico + 14 + rcm.width
            local r_sx = rx + (bw - r_tot) * 0.5
            c:draw_rrect({ x = r_sx, y = base_y - 58, w = r_ico, h = r_ico }, 11, {
              fill = "#2A0A14", stroke = "#FB7185", stroke_width = 1.4
            })
            c:draw_svg_asset("assets/sentiment_down.svg", { x = r_sx + 6, y = base_y - 52, w = r_ico - 12, h = r_ico - 12 })
            c:draw_text(r_cap, r_sx + r_ico + 14, base_y - 27, rcs)
          end)
        end
      end)
    end

    -- BEAT 3: Dynamic Title Yield -> Downstream Ripple Chain
    if a3 > 0.005 then
      c:with_layer({ opacity = a3 }, function()
        local ty = 500 - 252 * y3_title
        local tsc = 1.38 - 0.38 * y3_title
        c:with_transform({ scale = tsc, anchor = { w * 0.5, ty } }, function()
          local hdr = "DOWNSTREAM RIPPLE EFFECT"
          local hs = { font_size = 64, font_weight = 800, color = "#F8FAFC" }
          local hm = text.measure(hdr, hs)
          c:draw_text(hdr, (w - hm.width) * 0.5, ty, hs)
        end)

        local chain = {
          { at = 29.2, title = "Gas & Flights",  sub = "油价与机票上涨", col = "#F59E0B", ico = "assets/gas_flight.svg" },
          { at = 31.4, title = "Diesel Input",   sub = "工业关键成本",   col = "#FBBF24", ico = "assets/diesel.svg" },
          { at = 34.4, title = "Inflation",      sub = "全面推高通胀",   col = "#FB7185", ico = "assets/inflation.svg" },
          { at = 38.2, title = "Treasury Yield", sub = "美债收益率跟随", col = "#38BDF8", ico = "assets/treasury_yield.svg" }
        }
        local line_a = anim.interpolate(t, { 29.0, 29.6 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
        c:draw_line(220, 500, 1700, 500, { stroke = "#1E293B", stroke_width = 6, opacity = line_a })
        local nw = 340
        local gap = (1560 - nw * 4) / 3
        for i, nd in ipairs(chain) do
          local an = anim.interpolate(t, { nd.at, nd.at + 0.35 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
          local sn = anim.spring(math.max(0.0, t - nd.at), { mass = 1.0, stiffness = 240, damping = 20, from = 0.0, to = 1.0 })
          local nx = 180 + (i - 1) * (nw + gap)
          if an > 0.005 then
            c:with_transform({ y = (1.0 - sn) * 48 }, function()
              c:with_layer({ opacity = an }, function()
                c:draw_rrect({ x = nx, y = 368, w = nw, h = 256 }, 22, {
                  fill = "#0D1528", opacity = 0.96, stroke = nd.col, stroke_width = 2.0
                })
                c:draw_rrect({ x = nx + 28, y = 394, w = 64, h = 64 }, 16, {
                  fill = "#081020", stroke = nd.col, stroke_width = 1.5,
                  shadow = { dx = 0, dy = 0, blur = 12, color = nd.col }
                })
                c:draw_svg_asset(nd.ico, { x = nx + 38, y = 404, w = 44, h = 44 })
                c:draw_text(nd.title, nx + 28, 520, { font_size = 38, font_weight = 800, color = "#F8FAFC" })
                c:draw_text(nd.sub, nx + 28, 574, { font_size = 28, font_weight = 500, color = nd.col })
              end)
            end)
          end
        end
      end)
    end

    -- BEAT 4: Exit Polls & Final Lockup
    if a4 > 0.005 then
      c:with_layer({ opacity = a4 }, function()
        local tag = "NOVEMBER EXIT POLLS"
        local ts = { font_size = 32, font_weight = 700, letter_spacing = 3.0, color = "#38BDF8" }
        local tm = text.measure(tag, ts)
        c:draw_text(tag, (w - tm.width) * 0.5, 340, ts)

        local h4 = "GAS PRICES TOP OF MIND"
        local s4 = { font_size = 92, font_weight = 800, color = "#F8FAFC" }
        local m4 = text.measure(h4, s4)
        c:draw_text(h4, (w - m4.width) * 0.5, 474, s4)

        local sub = "“An oil-slicked blue wave”  ·  候选指标 #1：原油价格"
        local ss = { font_size = 40, font_weight = 600, color = "#F59E0B" }
        local sm = text.measure(sub, ss)
        c:draw_text(sub, (w - sm.width) * 0.5, 566, ss)
      end)
    end
  end)
end
