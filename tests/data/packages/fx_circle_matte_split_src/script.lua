function eval(sys, p)
  local w = math.max(1.0, sys.width)
  local h = math.max(1.0, sys.height)
  local r = math.min(w, h) * math.max(0.05, math.min(0.49, p.radius or 0.25))

  local mask_scene = canvas.render(w, h, function(c)
    c:draw_circle(w * 0.5, h * 0.5, r, { fill = "#FFFFFFFF" })
  end)

  return {
    passes = {
      { canvas = mask_scene, output = "rt_mask" }
    },
    exports = {
      final = "input_a",
      mask = "rt_mask"
    }
  }
end
