local function clamp(x, lo, hi)
  if x < lo then return lo end
  if x > hi then return hi end
  return x
end

function eval(sys, params)
  local radius = clamp(params.radius or 6.0, 0.0, 40.0)
  return {
    passes = {
      {
        shader = "blur_h",
        scale = 1.0,
        inputs = { u_src = "input_a" },
        output = "rt_h",
        uniforms = { u_radius = radius },
      },
      {
        shader = "blur_v",
        scale = 1.0,
        inputs = { u_src = "rt_h" },
        output = "final",
        uniforms = { u_radius = radius },
      },
    },
  }
end
