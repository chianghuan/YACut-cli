local function clamp(x, lo, hi)
  if x < lo then return lo end
  if x > hi then return hi end
  return x
end

function eval(sys, params)
  local threshold = clamp(params.threshold or 0.65, 0.0, 1.5)
  local intensity = clamp(params.intensity or 0.75, 0.0, 2.5)
  local radius = clamp(params.radius or 8.0, 1.0, 32.0)

  return {
    passes = {
      {
        shader = "extract_blur_h",
        scale = 0.5,
        inputs = { u_input = "input_a" },
        output = "rt_glow_h",
        uniforms = {
          u_threshold = threshold,
          u_radius = radius,
        },
      },
      {
        shader = "blur_v_combine",
        scale = 1.0,
        inputs = {
          u_input = "input_a",
          u_glow = "rt_glow_h",
        },
        output = "final",
        uniforms = {
          u_intensity = intensity,
          u_radius = radius,
        },
      },
    },
  }
end
