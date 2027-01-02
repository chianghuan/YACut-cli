local function clamp(v, lo, hi)
  if v < lo then return lo end
  if v > hi then return hi end
  return v
end

local function with_alpha(col, a)
  return { col[1], col[2], col[3], clamp(a, 0.0, 1.0) }
end

-- Smooth organic breathing-lamp curve in [0, 1] (soft valley, lush luminous peak)
local function breath_wave(phase)
  local u = 0.5 - 0.5 * math.cos(phase)
  return u * u * (3.0 - 2.0 * u)
end

function eval(sys, p)
  local w = sys.width or 1920.0
  local h = sys.height or 1080.0
  local time_sec = sys.time_sec or ((sys.progress or 0.0) * (sys.duration_sec or 60.0))
  local t = time_sec * (p.speed or 1.0)
  local intensity = clamp(p.intensity or 1.0, 0.0, 2.0)

  local base = p.base_color or { 0.02, 0.027, 0.055, 1.0 }
  local cool = p.cool_color or { 0.22, 0.74, 0.97, 1.0 }
  local warm = p.warm_color or { 1.0, 0.33, 0.21, 1.0 }
  local deep_blue = { cool[1] * 0.14, cool[2] * 0.54, cool[3] * 0.96, 1.0 }
  local crimson = { warm[1] * 0.95, warm[2] * 0.30, 0.58, 1.0 }

  local diag = math.sqrt(w * w + h * h)

  -- Global subtle master breath (~5.5 s cycle) so the whole canvas feels alive
  local master = breath_wave(t * 1.15)

  -- Deep obsidian base gradient that subtly lifts on inhale
  local lift = 1.0 + 0.35 * master
  local base_grad = canvas.linear_gradient(0, 0, w, h, {
    { 0.0, { base[1] * 1.45 * lift, base[2] * 1.65 * lift, base[3] * 1.95 * lift, 1.0 } },
    { 0.5, { base[1], base[2], base[3], 1.0 } },
    { 1.0, { base[1] * 1.50 * lift, base[2] * 0.95 * lift, base[3] * 1.30 * lift, 1.0 } },
  })

  -- Lobe 1: Primary electric cyan breathing lamp (left / upper-left, ~4.8 s cycle)
  local b1 = breath_wave(t * 1.30)
  local c1x = w * (0.25 + 0.07 * math.sin(t * 0.48))
  local c1y = h * (0.36 + 0.09 * math.cos(t * 0.41))
  local r1 = diag * (0.26 + 0.18 * b1)
  local a1 = (0.10 + 0.44 * b1) * intensity
  local g1 = canvas.radial_gradient(c1x, c1y, r1, {
    { 0.0, with_alpha(cool, a1) },
    { 0.38, with_alpha(deep_blue, a1 * 0.58) },
    { 1.0, with_alpha(deep_blue, 0.0) },
  })

  -- Lobe 2: Primary molten coral-red breathing lamp (right / lower-right, counter-phase ~5.2 s)
  local b2 = breath_wave(t * 1.20 + math.pi * 0.85)
  local c2x = w * (0.75 + 0.07 * math.cos(t * 0.45 + 0.7))
  local c2y = h * (0.62 + 0.09 * math.sin(t * 0.39 + 1.3))
  local r2 = diag * (0.27 + 0.19 * b2)
  local a2 = (0.10 + 0.42 * b2) * intensity
  local g2 = canvas.radial_gradient(c2x, c2y, r2, {
    { 0.0, with_alpha(warm, a2) },
    { 0.40, with_alpha(crimson, a2 * 0.55) },
    { 1.0, with_alpha(crimson, 0.0) },
  })

  -- Lobe 3: Deep cyan-blue under-glow breathing in harmony (lower-left)
  local b3 = breath_wave(t * 0.95 + 1.2)
  local c3x = w * (0.20 + 0.06 * math.cos(t * 0.34))
  local c3y = h * (0.80 + 0.07 * math.sin(t * 0.29))
  local r3 = diag * (0.22 + 0.14 * b3)
  local a3 = (0.07 + 0.28 * b3) * intensity
  local g3 = canvas.radial_gradient(c3x, c3y, r3, {
    { 0.0, with_alpha(deep_blue, a3) },
    { 0.50, with_alpha(cool, a3 * 0.35) },
    { 1.0, with_alpha(deep_blue, 0.0) },
  })

  -- Lobe 4: Warm crimson-magenta upper-right accent pulse
  local b4 = breath_wave(t * 1.05 + 3.6)
  local c4x = w * (0.80 + 0.06 * math.sin(t * 0.36 + 2.0))
  local c4y = h * (0.22 + 0.07 * math.cos(t * 0.31))
  local r4 = diag * (0.21 + 0.13 * b4)
  local a4 = (0.06 + 0.26 * b4) * intensity
  local g4 = canvas.radial_gradient(c4x, c4y, r4, {
    { 0.0, with_alpha(crimson, a4) },
    { 0.52, with_alpha(warm, a4 * 0.32) },
    { 1.0, with_alpha(crimson, 0.0) },
  })

  -- Gentle outer dark vignette for cinematic framing
  local vig = canvas.radial_gradient(w * 0.5, h * 0.5, diag * 0.60, {
    { 0.0, { 0.0, 0.0, 0.0, 0.0 } },
    { 0.72, { 0.0, 0.0, 0.0, 0.16 } },
    { 1.0, { 0.0, 0.0, 0.0, 0.50 } },
  })

  return canvas.render(function(c)
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { shader = base_grad })
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { shader = g1, blend_mode = "screen" })
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { shader = g2, blend_mode = "screen" })
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { shader = g3, blend_mode = "screen" })
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { shader = g4, blend_mode = "screen" })
    c:draw_rect({ x = 0, y = 0, w = w, h = h }, { shader = vig })
  end)
end
