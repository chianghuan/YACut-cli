local function clamp(x, lo, hi)
  if x < lo then return lo end
  if x > hi then return hi end
  return x
end

function eval(sys, params)
  local kc = params.key_color
  local key_r = 0.0
  local key_g = 0.7
  local key_b = 0.25
  if type(kc) == "table" then
    key_r = clamp(kc[1] or kc.r or kc.x or 0.0, 0.0, 1.0)
    key_g = clamp(kc[2] or kc.g or kc.y or 0.7, 0.0, 1.0)
    key_b = clamp(kc[3] or kc.b or kc.z or 0.25, 0.0, 1.0)
  end

  local similarity = clamp(params.similarity or 0.28, 0.01, 1.0)
  local smoothness = clamp(params.smoothness or 0.10, 0.0, 0.5)
  local despill = clamp(params.despill or 0.65, 0.0, 1.0)
  local edge_erode = clamp(params.edge_erode or 0.0, -4.0, 4.0)
  local feather = clamp(params.feather or 0.5, 0.0, 4.0)

  return {
    passes = {
      {
        shader = "key_matte",
        scale = 1.0,
        inputs = { u_input = "input_a" },
        output = "rt_matte",
        uniforms = {
          u_key_color = { key_r, key_g, key_b },
          u_similarity = similarity,
          u_smoothness = smoothness,
          u_despill = despill,
        },
      },
      {
        shader = "edge_refine",
        scale = 1.0,
        inputs = { u_matte = "rt_matte" },
        output = "final",
        uniforms = {
          u_edge_erode = edge_erode,
          u_feather = feather,
        },
      },
    },
  }
end
