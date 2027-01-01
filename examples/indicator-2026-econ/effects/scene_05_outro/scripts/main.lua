-- Final Recap (17.6s): Strong Spotlight Highlight on each mentioned card (scale 1.10x + halo + neon border, others dim to 0.32!)
function eval(sys, p)
  local w, h = 1920, 1080
  local t = sys.time_sec
  local dur = sys.duration_sec

  local fade_in  = anim.interpolate(t, { 0.0, 0.4 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
  local fade_out = anim.interpolate(t, { dur - 1.2, dur }, { 1.0, 0.0 }, { easing = "ease_in_cubic", extrapolate = "clamp" })
  local y_yield  = anim.interpolate(t, { 1.2, 2.2 }, { 0.0, 1.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })

  -- Spoken windows in local outro time:
  -- 0..2.8s: intro to vote -> 2.8..4.8s: Oil Prices -> 4.8..6.8s: S&P 500 -> 6.8..9.6s: 10-Year Treasury -> 9.6s+: all 3 balanced!
  local cards = {
    { s = 2.8, e = 4.8, num = "01", title = "Oil Prices",       stat = "> -10%",   desc = "Consumer Sentiment Drop",  col = "#F59E0B", rgb = { 0.96, 0.62, 0.04 }, ico = "assets/oil_drop.svg" },
    { s = 4.8, e = 6.8, num = "02", title = "S&P 500",          stat = "23 / 500", desc = "Majority of Market Value", col = "#38BDF8", rgb = { 0.22, 0.74, 0.97 }, ico = "assets/sp500.svg" },
    { s = 6.8, e = 9.6, num = "03", title = "10-Year Treasury", stat = "> 5%",     desc = "Global Borrowing Cost",    col = "#10B981", rgb = { 0.06, 0.73, 0.51 }, ico = "assets/treasury.svg" }
  }
  local in_spotlight_phase = (t >= 2.8 and t < 9.6)

  return canvas.render(w, h, function(c)
    c:with_layer({ opacity = fade_in * fade_out }, function()
      -- Title starts centered, yields up before spotlight cards appear
      local ty = 480 - 254 * y_yield
      local tsc = 1.32 - 0.32 * y_yield
      c:with_transform({ scale = tsc, anchor = { w * 0.5, ty } }, function()
        local hdr = "PICK YOUR 2026 INDICATOR OF THE YEAR"
        local hs = { font_size = 64, font_weight = 800, color = "#F8FAFC" }
        local hm = text.measure(hdr, hs)
        c:draw_text(hdr, (w - hm.width) * 0.5, ty, hs)
      end)

      local cards_a = anim.interpolate(t, { 2.0, 2.6 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
      if cards_a > 0.005 then
        local cw, ch = 490, 440
        local gap = 48
        local x0 = (w - (cw * 3 + gap * 2)) * 0.5

        for i, cd in ipairs(cards) do
          local cx = x0 + (i - 1) * (cw + gap)
          local cy = 312
          local focus_in  = anim.interpolate(t, { cd.s - 0.15, cd.s + 0.20 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
          local focus_out = anim.interpolate(t, { cd.e - 0.15, cd.e + 0.25 }, { 1.0, 0.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })
          local focus = focus_in * focus_out

          -- Dim non-focused cards strongly during spotlight phase!
          local dim_env = anim.interpolate(t, { 2.6, 3.0 }, { 0.0, 1.0 }, { easing = "ease_out_cubic", extrapolate = "clamp" })
                        * anim.interpolate(t, { 9.5, 10.1 }, { 1.0, 0.0 }, { easing = "ease_in_out_cubic", extrapolate = "clamp" })
          local card_alpha = cards_a * (1.0 - dim_env * (1.0 - focus) * 0.68)
          local card_scale = 1.0 + 0.10 * focus - 0.06 * dim_env * (1.0 - focus)
          local lift = -26.0 * focus

          c:with_transform({ y = lift, scale = card_scale, anchor = { cx + cw * 0.5, cy + ch * 0.5 } }, function()
            -- Bright radial halo behind the active spotlighted card
            if focus > 0.02 then
              local halo = canvas.radial_gradient(cx + cw * 0.5, cy + ch * 0.5, 360, {
                { 0.0, { cd.rgb[1], cd.rgb[2], cd.rgb[3], 0.42 * focus } },
                { 1.0, { cd.rgb[1], cd.rgb[2], cd.rgb[3], 0.0 } }
              })
              c:draw_rrect({ x = cx - 60, y = cy - 60, w = cw + 120, h = ch + 120 }, 60, { fill = halo })
            end

            c:with_layer({ opacity = card_alpha }, function()
              c:draw_rrect({ x = cx, y = cy, w = cw, h = ch }, 26, {
                fill = (focus > 0.5) and "#132242" or "#0B1222",
                opacity = 0.98,
                stroke = cd.col,
                stroke_width = 1.6 + 2.8 * focus
              })
              -- Glowing top accent bar on focused card
              if focus > 0.05 then
                c:draw_rrect({ x = cx + 38, y = cy + 16, w = cw - 76, h = 8 }, 4, {
                  fill = cd.col, opacity = focus
                })
              end
              c:draw_text(cd.num, cx + 38, cy + 78, { font_size = 40, font_weight = 800, color = cd.col })
              -- Matching top-right glowing semantic icon medallion (intensifies on spotlight!)
              c:draw_rrect({ x = cx + cw - 114, y = cy + 34, w = 76, h = 76 }, 20, {
                fill = "#081020", stroke = cd.col, stroke_width = 1.6 + 1.0 * focus,
                shadow = { dx = 0, dy = 0, blur = 12 + 12 * focus, color = cd.col }
              })
              c:draw_svg_asset(cd.ico, { x = cx + cw - 101, y = cy + 47, w = 50, h = 50 })
              c:draw_text(cd.title, cx + 38, cy + 150, { font_size = 46, font_weight = 800, color = "#F8FAFC" })
              c:draw_text(cd.stat, cx + 38, cy + 286, { font_size = 96, font_weight = 800, letter_spacing = -2.0, color = cd.col })
              c:draw_text(cd.desc, cx + 38, cy + 366, { font_size = 28, font_weight = 600, color = (focus > 0.5) and "#F8FAFC" or "#CBD5E1" })
            end)
          end)
        end
      end
    end)
  end)
end
