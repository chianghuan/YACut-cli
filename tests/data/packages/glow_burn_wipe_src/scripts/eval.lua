-- scripts/eval.lua (Lua 5.4 pure function sandbox)
-- Multi-Pass Bloom/Glow Burn Wipe transition planner.
-- Emits a conditional 1-pass short-circuit when glow <= 0.01, or a dynamic
-- multi-pass separable Gaussian / ping-pong bloom chain + final combine pass.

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
  local intensity = clamp(params.intensity or 1.0, 0.0, 2.0)
  local glow = clamp(params.glow or 1.2, 0.0, 3.0)
  local blur_passes = math.floor(clamp(params.blur_passes or 2, 1, 4) + 0.5)

  -- Smoothstep S-curve threshold for organic burn progression
  local threshold = p * p * (3.0 - 2.0 * p)
  local pulse = math.sin(p * math.pi)

  -- Aspect-aware breathing ember edge width and bloom strength
  local edge_width = (0.065 + 0.025 * math.min(aspect, 2.0) * 0.5) * intensity * pulse
  local glow_gain = glow * (0.45 + 0.55 * pulse) * math.max(intensity, 0.25)

  -- Warm-shifted ember color derived from params.edge_color ({r, g, b, a})
  local c = params.edge_color or { 1.0, 0.45, 0.1, 1.0 }
  local heat = 0.16 * pulse * math.min(intensity, 1.5)
  local edge_color = {
    clamp((c[1] or 1.0) + heat * 0.5, 0.0, 1.0),
    clamp((c[2] or 0.45) + heat * 0.35, 0.0, 1.0),
    clamp((c[3] or 0.1) * (1.0 - 0.25 * pulse), 0.0, 1.0),
    clamp(c[4] or 1.0, 0.0, 1.0),
  }

  local passes = {}

  -- Conditional short-circuit: skip all blur passes when glow <= 0.01
  if glow <= 0.01 then
    passes[#passes + 1] = {
      shader = "combine",
      scale = 1.0,
      inputs = {
        u_tex_a = "input_a",
        u_tex_b = "input_b",
        u_noise = "pkg:assets/noise_mask.png",
        u_glow = "builtin:black",
      },
      output = "final",
      uniforms = {
        u_burn_threshold = threshold,
        u_edge_width = edge_width,
        u_glow_gain = 0.0,
        u_edge_color = edge_color,
      },
    }
    return { passes = passes }
  end

  -- Pass 1: Extract bright burning ember mask + horizontal 9-tap blur at half-res
  passes[#passes + 1] = {
    shader = "glow_extract_h",
    scale = 0.5,
    inputs = {
      u_tex_a = "input_a",
      u_tex_b = "input_b",
      u_noise = "pkg:assets/noise_mask.png",
    },
    output = "rt_ping",
    uniforms = {
      u_burn_threshold = threshold,
      u_edge_width = edge_width,
      u_glow_gain = glow_gain,
      u_edge_color = edge_color,
    },
  }

  -- Pass 2: Vertical 9-tap Gaussian blur at half-res -> rt_glow
  passes[#passes + 1] = {
    shader = "blur_v",
    scale = 0.5,
    inputs = {
      u_src = "rt_ping",
    },
    output = "rt_glow",
    uniforms = {
      u_blur_dir = { 0.0, 1.0 },
      u_blur_radius = 1.0,
    },
  }

  -- Extra wide Kawase/separable ping-pong blur iterations at quarter-res
  for i = 2, blur_passes do
    local radius = 1.25 + (i - 1) * 0.85
    passes[#passes + 1] = {
      shader = "blur_v",
      scale = 0.25,
      inputs = {
        u_src = "rt_glow",
      },
      output = "rt_ping",
      uniforms = {
        u_blur_dir = { 1.0, 0.0 },
        u_blur_radius = radius,
      },
    }
    passes[#passes + 1] = {
      shader = "blur_v",
      scale = 0.25,
      inputs = {
        u_src = "rt_ping",
      },
      output = "rt_glow",
      uniforms = {
        u_blur_dir = { 0.0, 1.0 },
        u_blur_radius = radius,
      },
    }
  end

  -- Final Pass: Combine A/B burn wipe + crisp ember edge + soft bloom halo
  passes[#passes + 1] = {
    shader = "combine",
    scale = 1.0,
    inputs = {
      u_tex_a = "input_a",
      u_tex_b = "input_b",
      u_noise = "pkg:assets/noise_mask.png",
      u_glow = "rt_glow",
    },
    output = "final",
    uniforms = {
      u_burn_threshold = threshold,
      u_edge_width = edge_width,
      u_glow_gain = glow_gain,
      u_edge_color = edge_color,
    },
  }

  return { passes = passes }
end
