-- scripts/eval.lua (Lua 5.4 pure function sandbox)
-- Derives 4 shader uniforms from 2 user-facing params (intensity, edge_color)
-- and system context (progress, duration_sec, width, height, aspect).

local function clamp(x, lo, hi)
  if x < lo then
    return lo
  end
  if x > hi then
    return hi
  end
  return x
end

function eval(sys, params)
  local p = clamp(sys.progress or 0.0, 0.0, 1.0)
  local aspect = sys.aspect or 1.0
  local k = clamp(params.intensity or 1.0, 0.0, 2.0)

  -- Smoothstep S-curve threshold for organic burn progression
  local threshold = p * p * (3.0 - 2.0 * p)
  local pulse = math.sin(p * math.pi)

  -- Aspect-aware breathing edge width and peak ember glow boost
  local edge_width = (0.07 + 0.03 * math.min(aspect, 2.0) * 0.5) * k * pulse
  local glow_gain = 1.6 * k * (0.4 + 0.6 * pulse)

  -- Warm-shifted ember color derived from params.edge_color ({r, g, b, a})
  local c = params.edge_color or { 1.0, 0.45, 0.1, 1.0 }
  local heat = 0.18 * pulse * math.min(k, 1.5)
  local r = clamp((c[1] or 1.0) + heat * 0.5, 0.0, 1.0)
  local g = clamp((c[2] or 0.45) + heat * 0.35, 0.0, 1.0)
  local b = clamp((c[3] or 0.1) * (1.0 - 0.25 * pulse), 0.0, 1.0)
  local a = clamp(c[4] or 1.0, 0.0, 1.0)

  return {
    u_burn_threshold = threshold,
    u_edge_width = edge_width,
    u_glow_gain = glow_gain,
    u_edge_color = { r, g, b, a },
  }
end
