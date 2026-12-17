// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "bench_harness.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "yacut/hal/renderer.hpp"
#include "yacut/pipeline/lottie_decoder.hpp"

namespace yacut::bench {
namespace {

std::string make_bench_lottie_json(int w, int h) {
  std::ostringstream os;
  os << R"({"v":"5.7.4","fr":30,"ip":0,"op":60,"w":)" << w << R"(,"h":)" << h
     << R"(,"nm":"BenchAnim","ddd":0,"assets":[],"layers":[)"
     << R"({"ddd":0,"ind":1,"ty":4,"nm":"MovingRect","sr":1,"ks":{)"
     << R"("o":{"a":0,"k":85},)"
     << R"("r":{"a":1,"k":[{"t":0,"s":[0],"e":[360]},{"t":60}]},)"
     << R"("p":{"a":1,"k":[{"t":0,"s":[120,180,0],"e":[520,180,0]},{"t":60}]},)"
     << R"("a":{"a":0,"k":[0,0,0]},"s":{"a":0,"k":[100,100,100]}},)"
     << R"("shapes":[{"ty":"gr","it":[)"
     << R"({"ty":"rc","d":1,"s":{"a":0,"k":[180,120]},"p":{"a":0,"k":[0,0]},"r":{"a":0,"k":18}},)"
     << R"({"ty":"fl","c":{"a":0,"k":[0.15,0.72,0.95,1]},"o":{"a":0,"k":100}},)"
     << R"({"ty":"tr","p":{"a":0,"k":[0,0]},"a":{"a":0,"k":[0,0]},"s":{"a":0,"k":[100,100]},"r":{"a":0,"k":0},"o":{"a":0,"k":100}})"
     << R"(]}],"ip":0,"op":60,"st":0},)"
     << R"({"ddd":0,"ind":2,"ty":4,"nm":"Circle","sr":1,"ks":{)"
     << R"("o":{"a":0,"k":90},"r":{"a":0,"k":0},)"
     << R"("p":{"a":1,"k":[{"t":0,"s":[500,120,0],"e":[140,260,0]},{"t":60}]},)"
     << R"("a":{"a":0,"k":[0,0,0]},"s":{"a":0,"k":[100,100,100]}},)"
     << R"("shapes":[{"ty":"gr","it":[)"
     << R"({"ty":"el","d":1,"s":{"a":0,"k":[120,120]},"p":{"a":0,"k":[0,0]}},)"
     << R"({"ty":"fl","c":{"a":0,"k":[0.98,0.35,0.25,1]},"o":{"a":0,"k":100}},)"
     << R"({"ty":"tr","p":{"a":0,"k":[0,0]},"a":{"a":0,"k":[0,0]},"s":{"a":0,"k":[100,100]},"r":{"a":0,"k":0},"o":{"a":0,"k":100}})"
     << R"(]}],"ip":0,"op":60,"st":0}]})";
  return os.str();
}

}  // namespace

void run_lottie_benchmarks(BenchContext& ctx) {
  const auto lottie_640 = (ctx.temp_dir() / "bench_640.json").string();
  {
    std::ofstream out(lottie_640, std::ios::binary);
    out << make_bench_lottie_json(640, 360);
  }
  pipeline::LottieAnimationDecoder dec640;
  if (dec640.open(lottie_640, 640U).ok()) {
    std::uint64_t frame_idx = 0;
    ctx.run(
        "lottie_render_640x360", "lottie", 5, 60,
        [&]() {
          auto f = dec640.render_at(std::chrono::microseconds((frame_idx++ % 60U) * 33'333ULL));
          if (!f) {
            std::cerr << "lottie_render_640x360 failed\n";
            std::exit(1);
          }
          const auto* tex = f.value().as<hal::GpuTexture>();
          BenchContext::sink =
              BenchContext::sink + static_cast<double>(tex != nullptr ? tex->width : 0U);
        },
        1.0, "fps");
  }

  const auto lottie_1080 = (ctx.temp_dir() / "bench_1080.json").string();
  {
    std::ofstream out(lottie_1080, std::ios::binary);
    out << make_bench_lottie_json(1920, 1080);
  }
  pipeline::LottieAnimationDecoder dec1080;
  if (dec1080.open(lottie_1080, 1920U).ok()) {
    std::uint64_t frame_idx = 0;
    ctx.run(
        "lottie_render_1080p", "lottie", 5, 40,
        [&]() {
          auto f = dec1080.render_at(std::chrono::microseconds((frame_idx++ % 60U) * 33'333ULL));
          if (!f) {
            std::cerr << "lottie_render_1080p failed\n";
            std::exit(1);
          }
          const auto* tex = f.value().as<hal::GpuTexture>();
          BenchContext::sink =
              BenchContext::sink + static_cast<double>(tex != nullptr ? tex->width : 0U);
        },
        1.0, "fps");
  }
}

}  // namespace yacut::bench
