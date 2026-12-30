function eval(sys, p)
  local draw_p = math.max(0.25, math.min(1.0, sys.progress * 1.4 + 0.25))
  local turb = canvas.noise({
    kind = "turbulence",
    freq = 0.05,
    octaves = 3,
    seed = 7.0
  })

  local sksl = [[
    uniform vec4 u_hdr_emit;
    uniform shader u_noise;
    half4 main(float2 xy) {
      half4 n = u_noise.eval(xy);
      vec3 rgb = u_hdr_emit.rgb + vec3(n.rgb) * 0.45;
      return half4(half3(rgb), 1.0);
    }
  ]]

  local hdr_brush = canvas.shader(sksl, {
    u_hdr_emit = { 3.2, 1.75, 0.55, 1.0 }
  }, {
    u_noise = turb
  })

  local scene = canvas.render(376, 236, function(c)
    c:with_transform({ x = 28, y = 28 }, function()
      local curve = canvas.path("M 24 140 C 90 40, 210 40, 286 90")
      c:draw_path(curve, {
        stroke = "#FFFFFF",
        shader = hdr_brush,
        stroke_width = 12,
        stroke_linecap = "round",
        trim = { 0.0, draw_p }
      })
      local tip_x, tip_y, tip_deg = curve:pos_tan(draw_p)
      c:with_transform({ x = tip_x, y = tip_y, rotate = tip_deg }, function()
        c:draw_path(canvas.path("M -18 -11 L 4 0 L -18 11"), {
          stroke = "#FFFFFF",
          shader = hdr_brush,
          stroke_width = 10,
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
        uniforms = { u_bloom_gain = p.bloom_gain or 1.35 },
        output = "final"
      }
    }
  }
end
