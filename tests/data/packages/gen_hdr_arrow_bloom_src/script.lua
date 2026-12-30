function eval(sys, p)
  local draw_p = math.max(0.25, math.min(1.0, sys.progress * 1.4 + 0.25))
  local turb = canvas.noise({
    kind = "turbulence",
    freq = 0.04,
    octaves = 3,
    seed = 7.0
  })

  -- Electric neon cyan-to-magenta procedural SkSL brush with subtle plasma noise.
  local sksl = [[
    uniform vec4 u_col_a;
    uniform vec4 u_col_b;
    uniform shader u_noise;
    half4 main(float2 xy) {
      float t = clamp((xy.x - 40.0) / 260.0, 0.0, 1.0);
      half4 n = u_noise.eval(xy);
      vec3 base = mix(u_col_a.rgb, u_col_b.rgb, t);
      vec3 rgb = base + vec3(n.rgb) * 0.35;
      return half4(half3(rgb), 1.0);
    }
  ]]

  local neon_brush = canvas.shader(sksl, {
    u_col_a = { 0.05, 1.85, 2.40, 1.0 },
    u_col_b = { 2.35, 0.18, 1.95, 1.0 }
  }, {
    u_noise = turb
  })

  local scene = canvas.render(376, 236, function(c)
    c:with_transform({ x = 28, y = 28 }, function()
      local curve = canvas.path("M 24 140 C 90 40, 210 40, 286 90")
      local tip = canvas.path("M -18 -11 L 4 0 L -18 11")
      local tip_x, tip_y, tip_deg = curve:pos_tan(draw_p)

      -- Outer saturated neon tube body.
      c:draw_path(curve, {
        stroke = "#FFFFFF",
        shader = neon_brush,
        stroke_width = 13,
        stroke_linecap = "round",
        trim = { 0.0, draw_p }
      })
      c:with_transform({ x = tip_x, y = tip_y, rotate = tip_deg }, function()
        c:draw_path(tip, {
          stroke = "#FFFFFF",
          shader = neon_brush,
          stroke_width = 11,
          stroke_linecap = "round",
          stroke_linejoin = "round"
        })
      end)

      -- Blazing pure-white inner neon filament core.
      c:draw_path(curve, {
        stroke = "#FFFFFF",
        stroke_width = 4.5,
        stroke_linecap = "round",
        trim = { 0.0, draw_p }
      })
      c:with_transform({ x = tip_x, y = tip_y, rotate = tip_deg }, function()
        c:draw_path(tip, {
          stroke = "#FFFFFF",
          stroke_width = 3.8,
          stroke_linecap = "round",
          stroke_linejoin = "round"
        })
      end)
    end)
  end)

  return {
    passes = {
      { canvas = scene, output = "rt_vec" },
      {
        shader = "blur_h",
        inputs = { u_src = "rt_vec" },
        output = "rt_blur_h"
      },
      {
        shader = "bloom",
        inputs = { u_vec = "rt_vec", u_blur = "rt_blur_h" },
        uniforms = { u_bloom_gain = p.bloom_gain or 1.45 },
        output = "final"
      }
    }
  }
end
