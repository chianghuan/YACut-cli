-- Round 2: S&P 500 Concentration (Kenny Malone + Scott Horsley, 72.0s local; bell at t=4.2s)
-- Upgraded: High-impact Area-Expansion Ribbon (Tiny 4.6% Count Sliver -> Explodes into >50% Majority Market Value Block!)
-- + Dynamic centered-to-top title yield before company cards! Zero fabricated numbers.
function eval(sys, p)
  local w, h = 1920, 1080
  local t = sys.time_sec

  local rem = math.max(0.0, math.min(60.0, 60.0 - math.max(0.0, t - 4.2)))
  local show_clock = anim.interpolate(t, { 3.6, 4.2 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })

  -- Beat 1 (0 -> 16.0s): "23" centered slam (4.5..7.5s) -> yields up -> Explosive 4.6% vs >50% Area-Expansion Chart!
  local a1 = anim.interpolate(t, { 0.0, 0.5 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
           * anim.interpolate(t, { 15.5, 16.3 }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })
  local s1_num = anim.spring(math.max(0.0, t - 4.8), { mass = 1.0, stiffness = 260, damping = 22, from = 0.0, to = 1.0 })
  local y1_yield = anim.interpolate(t, { 7.4, 8.4 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })
  local exp_u = anim.interpolate(t, { 8.4, 11.4 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })

  -- Beat 2 (16.1 -> 47.0s): "TIED TO THE AI BOOM" starts centered -> yields up before cards pop in
  local a2 = anim.interpolate(t, { 16.1, 16.6 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
           * anim.interpolate(t, { 46.4, 47.2 }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })
  local y2_yield = anim.interpolate(t, { 16.8, 17.7 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })

  -- Beat 3 (47.0 -> 72.0s): Concentration Risk -> Retirement Savings
  local a3 = anim.interpolate(t, { 47.0, 47.6 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })

  return canvas.render(w, h, function(c)
    if show_clock > 0.01 then
      c:with_layer({ opacity = show_clock }, function()
        local clk = string.format("00:%02d", math.ceil(rem))
        local cs = { font_size = 32, font_weight = 800, letter_spacing = 2.0, color = (rem <= 10) and "#FB7185" or "#38BDF8" }
        local cm = text.measure(clk, cs)
        local pw = cm.width + 56
        c:draw_rrect({ x = (w - pw) * 0.5, y = 104, w = pw, h = 50 }, 25, {
          fill = "#071828", stroke = (rem <= 10) and "#FB7185" or "#38BDF8", stroke_width = 1.6
        })
        c:draw_text(clk, (w - cm.width) * 0.5, 129 + cm.baseline_centered, cs)
      end)
    end

    -- BEAT 1: "23" Centered Slam -> Yields Up -> Explosive 4.6% Sliver to >50% Majority Block!
    if a1 > 0.005 then
      c:with_layer({ opacity = a1 }, function()
        -- Hero Title yields from center (y=490, scale=1.5) to top (y=226, scale=0.82)
        local ty = 490 - 264 * y1_yield
        local tsc = (0.88 + 0.12 * s1_num) * (1.42 - 0.62 * y1_yield)
        c:with_transform({ scale = tsc, anchor = { w * 0.5, ty } }, function()
          -- Glowing cyan S&P 500 hero medallion for Act 3 opening title (fades out cleanly as title yields up)
          local hero_ico_a = 1.0 - y1_yield
          if hero_ico_a > 0.01 then
            c:with_layer({ opacity = hero_ico_a }, function()
              c:draw_rrect({ x = w * 0.5 - 40, y = ty - 156, w = 80, h = 80 }, 20, {
                fill = "#071828", stroke = "#38BDF8", stroke_width = 1.8,
                shadow = { dx = 0, dy = 0, blur = 18, color = "#38BDF8" }
              })
              c:draw_svg_asset("assets/sp500.svg", { x = w * 0.5 - 27, y = ty - 143, w = 54, h = 54 })
            end)
          end

          local h1 = "23 COMPANIES  =  S&P 500 MAJORITY"
          local s1 = { font_size = 64, font_weight = 800, letter_spacing = -1.0, color = "#F8FAFC" }
          local m1 = text.measure(h1, s1)
          c:draw_text(h1, (w - m1.width) * 0.5, ty, s1)
        end)

        -- Sleek FinTech Sankey Area-Expansion Telemetry Diagram
        local diag_a = anim.interpolate(t, { 8.0, 8.7 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
        if diag_a > 0.005 then
          c:with_layer({ opacity = diag_a }, function()
            -- Frosted dark-glass container
            local px, py, pw, ph = 136, 260, 1648, 594
            local pbg = canvas.linear_gradient(px, py, px, py + ph, {
              { 0.0, { 0.032, 0.055, 0.115, 0.86 } },
              { 1.0, { 0.018, 0.030, 0.068, 0.92 } }
            })
            c:draw_rrect({ x = px, y = py, w = pw, h = ph }, 24, {
              fill = pbg, stroke = "#334155", stroke_width = 1.2
            })
            local spec = canvas.linear_gradient(px + 90, py, px + pw - 90, py, {
              { 0.0, { 0.2, 0.7, 1.0, 0.0 } },
              { 0.5, { 0.4, 0.85, 1.0, 0.55 } },
              { 1.0, { 0.2, 0.7, 1.0, 0.0 } }
            })
            c:draw_line(px + 90, py + 1, px + pw - 90, py + 1, { stroke = spec, stroke_width = 1.6 })

            local bx, bw = 192, 1536
            local sliver_w = bw * (23.0 / 500.0) -- Exact 4.6% = 70.66 px
            local top_y, top_h = 336, 76
            local bot_y, bot_h = 568, 224
            local maj_w = math.max(sliver_w, sliver_w + (bw * 0.52 - sliver_w) * exp_u)
            local pulse = 0.5 + 0.5 * math.sin(t * 4.5)

            -- TOP BAR: Share of Companies (500-company micro-tick ruler + glowing 4.6% neon sliver)
            c:draw_text("BY COMPANY COUNT · 公司数量占比 (500 家)", bx, top_y - 18, {
              font_size = 24, font_weight = 700, letter_spacing = 1.8, color = "#94A3B8"
            })
            c:draw_rrect({ x = bx, y = top_y, w = bw, h = top_h }, 12, {
              fill = "#0B1325", stroke = "#1E293B", stroke_width = 1.4
            })
            -- Micro ruler ticks representing the 477 other companies
            for tx = bx + sliver_w + 18, bx + bw - 14, 24 do
              c:draw_line(tx, top_y + 18, tx, top_y + top_h - 18, { stroke = "#334155", stroke_width = 1.5, opacity = 0.45 })
            end
            -- Glowing 23-company sliver (4.6%)
            local slv_grad = canvas.linear_gradient(bx, top_y, bx + sliver_w, top_y + top_h, {
              { 0.0, "#7DD3FC" },
              { 1.0, "#0284C7" }
            })
            c:draw_rrect({ x = bx, y = top_y, w = sliver_w, h = top_h }, 12, {
              fill = slv_grad, shadow = { dx = 0, dy = 0, blur = 18, color = "#38BDF8" }
            })
            c:draw_text("23", bx + 15, top_y + 50, { font_size = 32, font_weight = 800, color = "#030712" })
            c:draw_text("4.6%", bx + sliver_w + 18, top_y + 46, { font_size = 24, font_weight = 800, color = "#38BDF8" })
            c:draw_text("vs  477 OTHER COMPANIES (95.4%)", bx + sliver_w + 92, top_y + 46, {
              font_size = 23, font_weight = 600, color = "#64748B"
            })

            -- SMOOTH CUBIC BEZIER SANKEY FLOW RIBBON (4.6% sliver -> >50% majority!)
            local y1 = top_y + top_h
            local y2 = bot_y
            local cy1 = y1 + (y2 - y1) * 0.52
            local cy2 = y1 + (y2 - y1) * 0.48
            local ribbon_d = string.format(
              "M %.1f %.1f L %.1f %.1f C %.1f %.1f %.1f %.1f %.1f %.1f L %.1f %.1f Z",
              bx, y1,
              bx + sliver_w, y1,
              bx + sliver_w, cy1,
              bx + maj_w, cy2,
              bx + maj_w, y2,
              bx, y2
            )
            local rib_grad = canvas.linear_gradient(bx, y1, bx + maj_w * 0.6, y2, {
              { 0.0, { 0.14, 0.72, 1.00, 0.42 } },
              { 0.5, { 0.08, 0.52, 0.96, 0.24 } },
              { 1.0, { 0.05, 0.42, 0.88, 0.16 } }
            })
            c:draw_path(ribbon_d, { fill = rib_grad })

            -- Glowing S-curve energy edge + inner flow streamlines
            local edge_d = string.format(
              "M %.1f %.1f C %.1f %.1f %.1f %.1f %.1f %.1f",
              bx + sliver_w, y1,
              bx + sliver_w, cy1,
              bx + maj_w, cy2,
              bx + maj_w, y2
            )
            c:draw_path(edge_d, {
              stroke = "#7DD3FC", stroke_width = 2.6, shadow = { dx = 0, dy = 0, blur = 12, color = "#38BDF8" }
            })
            for _, f in ipairs({ 0.25, 0.50, 0.75 }) do
              local sx = bx + sliver_w * f
              local ex = bx + maj_w * f
              local mid_d = string.format(
                "M %.1f %.1f C %.1f %.1f %.1f %.1f %.1f %.1f",
                sx, y1, sx, cy1, ex, cy2, ex, y2
              )
              c:draw_path(mid_d, { stroke = "#38BDF8", stroke_width = 1.0, opacity = 0.26 })
            end

            -- BOTTOM MASSIVE BLOCK: Share of S&P 500 Market Value (> 50% Majority!)
            c:draw_text("BY MARKET VALUE · 标普 500 总市值占比", bx, bot_y - 18, {
              font_size = 24, font_weight = 700, letter_spacing = 1.8, color = "#38BDF8"
            })
            c:draw_rrect({ x = bx, y = bot_y, w = bw, h = bot_h }, 18, {
              fill = "#0B1325", stroke = "#1E293B", stroke_width = 1.5
            })

            -- Ambient neon under-glow clipped smoothly inside glass container (no hard box edges)
            c:with_clip({ x = px + 4, y = py + 4, w = pw - 8, h = ph - 8 }, function()
              local maj_glow = canvas.radial_gradient(bx + maj_w * 0.5, bot_y + bot_h * 0.5, maj_w * 0.55, {
                { 0.0, { 0.08, 0.68, 1.00, 0.22 + 0.07 * pulse } },
                { 1.0, { 0.08, 0.68, 1.00, 0.0 } }
              })
              c:draw_circle(bx + maj_w * 0.5, bot_y + bot_h * 0.5, maj_w * 0.55, { fill = maj_glow })
            end)

            local hero_grad = canvas.linear_gradient(bx, bot_y, bx + maj_w, bot_y + bot_h, {
              { 0.0, { 0.02, 0.36, 0.72, 0.92 } },
              { 0.6, { 0.06, 0.64, 0.96, 0.94 } },
              { 1.0, { 0.32, 0.85, 1.00, 0.98 } }
            })
            c:draw_rrect({ x = bx, y = bot_y, w = maj_w, h = bot_h }, 18, {
              fill = hero_grad, stroke = "#7DD3FC", stroke_width = 1.6
            })
            -- Subtle tech grid overlay inside the majority block
            for gx = bx + 64, bx + maj_w - 24, 64 do
              c:draw_line(gx, bot_y + 12, gx, bot_y + bot_h - 12, { stroke = "#E0F2FE", stroke_width = 1.0, opacity = 0.14 })
            end

            -- 50% Majority vertical laser threshold + floating pill badge
            local mid_x = bx + bw * 0.5
            c:draw_line(mid_x, bot_y - 24, mid_x, bot_y + bot_h + 16, {
              stroke = "#F8FAFC", stroke_width = 2.2, opacity = 0.90, stroke_dasharray = { 6, 5 }
            })
            c:draw_rrect({ x = mid_x - 42, y = bot_y - 44, w = 84, h = 28 }, 14, {
              fill = "#0F172A", stroke = "#F8FAFC", stroke_width = 1.4
            })
            c:draw_text("50%", mid_x - 21, bot_y - 24, { font_size = 18, font_weight = 800, color = "#F8FAFC" })

            -- Bold hero callout + AI silicon chip icon inside the >50% block
            if exp_u > 0.35 then
              local txt_a = math.min(1.0, (exp_u - 0.35) / 0.4)
              c:with_layer({ opacity = txt_a }, function()
                c:draw_rrect({ x = bx + 36, y = bot_y + 38, w = 64, h = 64 }, 16, {
                  fill = { 0.02, 0.06, 0.14, 0.22 }, stroke = "#082F49", stroke_width = 1.6
                })
                c:draw_svg_asset("assets/ai_chip.svg", { x = bx + 46, y = bot_y + 48, w = 44, h = 44 })
                c:draw_text("23 COMPANIES", bx + 118, bot_y + 90, {
                  font_size = 52, font_weight = 800, color = "#030712"
                })
                c:draw_text("> 50%  MAJORITY OF S&P 500", bx + 38, bot_y + 158, {
                  font_size = 40, font_weight = 800, color = "#082F49"
                })
                c:draw_text("ONLY 4.6% OF THE INDEX  ·  > HALF THE VALUE", bx + 38, bot_y + 200, {
                  font_size = 20, font_weight = 700, letter_spacing = 1.8, color = "#0C4A6E"
                })
              end)
            end

            -- Muted 477 companies + corporate skyline icon compressed on right side
            c:draw_rrect({ x = mid_x + 48, y = bot_y + 56, w = 58, h = 58 }, 14, {
              fill = "#131F36", stroke = "#334155", stroke_width = 1.4
            })
            c:draw_svg_asset("assets/buildings.svg", { x = mid_x + 56, y = bot_y + 64, w = 42, h = 42 })
            c:draw_text("477 COMPANIES", mid_x + 122, bot_y + 102, {
              font_size = 42, font_weight = 700, color = "#64748B"
            })
            c:draw_text("< 50% REMAINING VALUE", mid_x + 48, bot_y + 158, {
              font_size = 28, font_weight = 600, color = "#475569"
            })
          end)
        end
      end)
    end

    -- BEAT 2: Dynamic Title Yield -> Named Companies Popping In
    if a2 > 0.005 then
      c:with_layer({ opacity = a2 }, function()
        local ty = 500 - 264 * y2_yield
        local tsc = 1.42 - 0.42 * y2_yield
        c:with_transform({ scale = tsc, anchor = { w * 0.5, ty } }, function()
          local hdr = "TIED TO THE AI BOOM"
          local hs = { font_size = 64, font_weight = 800, color = "#F8FAFC" }
          local hm = text.measure(hdr, hs)
          c:draw_text(hdr, (w - hm.width) * 0.5, ty, hs)
        end)

        local firms = {
          { at = 17.5, name = "Apple",             role = "S&P 500 Top 23",             col = "#E2E8F0", ico = "assets/apple.svg" },
          { at = 18.2, name = "Nvidia",            role = "S&P 500 Top 23",             col = "#34D399", ico = "assets/nvidia.svg" },
          { at = 19.0, name = "Microsoft",         role = "S&P 500 Top 23",             col = "#38BDF8", ico = "assets/microsoft.svg" },
          { at = 28.5, name = "Micron Technology", role = "AI Memory",                  col = "#818CF8", ico = "assets/micron.svg" },
          { at = 32.2, name = "AMD",               role = "AI Processors & Chips",      col = "#F59E0B", ico = "assets/amd.svg" },
          { at = 36.2, name = "Walmart",           role = "AI Shopping Tool · +3% Jump", col = "#38BDF8", ico = "assets/walmart.svg", highlight = true }
        }

        local cw, ch = 500, 210
        local gap_x, gap_y = 40, 38
        local x0 = (w - (cw * 3 + gap_x * 2)) * 0.5
        local y0 = 300

        for i, fm in ipairs(firms) do
          local col_i = (i - 1) % 3
          local row_i = math.floor((i - 1) / 3)
          local fx = x0 + col_i * (cw + gap_x)
          local fy = y0 + row_i * (ch + gap_y)
          local af = anim.interpolate(t, { fm.at, fm.at + 0.35 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
          local sf = anim.spring(math.max(0.0, t - fm.at), { mass = 1.0, stiffness = 240, damping = 20, from = 0.0, to = 1.0 })
          if af > 0.005 then
            local show_jump = (fm.highlight and t >= 42.5)
            local pop_sc = show_jump and (1.0 + 0.06 * anim.spring(math.max(0.0, t - 42.5), { mass = 1.0, stiffness = 280, damping = 18, from = 0.0, to = 1.0 })) or 1.0
            c:with_transform({ y = (1.0 - sf) * 44, scale = pop_sc, anchor = { fx + cw * 0.5, fy + ch * 0.5 } }, function()
              c:with_layer({ opacity = af }, function()
                local accent = show_jump and "#34D399" or fm.col
                c:draw_rrect({ x = fx, y = fy, w = cw, h = ch }, 22, {
                  fill = show_jump and "#0C253A" or "#0D1528",
                  opacity = 0.96,
                  stroke = accent,
                  stroke_width = show_jump and 3.0 or 1.8
                })
                c:draw_rrect({ x = fx + 28, y = fy + 36, w = 64, h = 64 }, 16, {
                  fill = "#081020", stroke = accent, stroke_width = 1.5,
                  shadow = { dx = 0, dy = 0, blur = 12, color = accent }
                })
                c:draw_svg_asset(fm.ico, { x = fx + 38, y = fy + 46, w = 44, h = 44 })
                c:draw_text(fm.name, fx + 110, fy + 82, { font_size = 38, font_weight = 800, color = "#F8FAFC" })
                local sub_txt = fm.highlight and (show_jump and "AI Shopping Tool → Stock +3%" or "Wait... Walmart?!") or fm.role
                c:draw_text(sub_txt, fx + 30, fy + 158, {
                  font_size = 28, font_weight = 600, color = accent
                })
              end)
            end)
          end
        end
      end)
    end

    -- BEAT 3: Concentration Risk & Retirement Savings
    if a3 > 0.005 then
      c:with_layer({ opacity = a3 }, function()
        local tag = "CONCENTRATION RISK"
        local ts = { font_size = 34, font_weight = 700, letter_spacing = 3.0, color = "#FB7185" }
        local tm = text.measure(tag, ts)
        c:draw_text(tag, (w - tm.width) * 0.5, 310, ts)

        local h3 = "IF AI SLOWS OR COLLAPSES"
        local s3 = { font_size = 86, font_weight = 800, color = "#F8FAFC" }
        local m3 = text.measure(h3, s3)
        c:draw_text(h3, (w - m3.width) * 0.5, 444, s3)

        local sub = "RETIREMENT SAVINGS MOVE WITH IT  ·  标普 500 集中度风险"
        local ss = { font_size = 40, font_weight = 600, color = "#38BDF8" }
        local sm = text.measure(sub, ss)
        c:draw_text(sub, (w - sm.width) * 0.5, 540, ss)

        local pill = "23 / 500 COMPANIES = MAJORITY OF S&P 500"
        local ps = { font_size = 30, font_weight = 700, letter_spacing = 1.5, color = "#E0F2FE" }
        local pm = text.measure(pill, ps)
        local pw = pm.width + 64
        c:draw_rrect({ x = (w - pw) * 0.5, y = 612, w = pw, h = 64 }, 32, {
          fill = "#0C253A", stroke = "#38BDF8", stroke_width = 1.8
        })
        c:draw_text(pill, (w - pm.width) * 0.5, 644 + pm.baseline_centered, ps)
      end)
    end
  end)
end
