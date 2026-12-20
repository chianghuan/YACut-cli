function eval(ctx)
  return {
    uniforms = {
      progress = ctx.sys.progress,
      gain = math.sin(ctx.sys.time_sec) * 0.5 + 0.5
    }
  }
end
