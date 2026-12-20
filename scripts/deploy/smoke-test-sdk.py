#!/usr/bin/env python3
"""External C++20 SDK consumer smoke test for YACut.

Installs nothing into the repo: creates a standalone temporary CMake project
that finds `YACut` via `find_package(YACut CONFIG REQUIRED)` using ONLY the
installed SDK prefix (`include/`, `lib/cmake/YACut/`, `lib/`, `bin/`), builds
it, and runs the resulting binary to verify header hygiene, symbol export,
and runtime execution.
"""

from __future__ import annotations

import argparse
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import tempfile


REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]

CONSUMER_CMAKELISTS = """\
cmake_minimum_required(VERSION 3.25)
project(yacut_sdk_smoke LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(YACut CONFIG REQUIRED)

add_executable(sdk_smoke main.cpp)
target_link_libraries(sdk_smoke PRIVATE YACut::yacut)
"""

CONSUMER_MAIN_CPP = """\
#include <iostream>
#include <memory>
#include <string>

#include "yacut/config.hpp"
#include "yacut/core/backend/backend_registry.hpp"
#include "yacut/core/version.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/draft/draft_validator.hpp"
#include "yacut/editor/editor.hpp"
#include "yacut/editor/media_probe.hpp"
#include "yacut/editor/presets.hpp"
#include "yacut/sdk.hpp"

namespace {

class DummyAssetOpener final : public yacut::draft::AssetOpener {
 public:
  yacut::core::Status open(std::string_view, std::string_view) override { return {}; }
};

}  // namespace

int main(int argc, char** argv) {
  std::cout << "sdk_version=" << yacut::core::version() << "\\n";

  const auto wf = yacut::editor::list_workflow_presets();
  if (wf.empty()) {
    std::cerr << "FAIL: empty workflow presets\\n";
    return 1;
  }

  const auto report = yacut::draft::validate_draft_json(
      R"({"version":1,"canvas":{"width":1280,"height":720},"assets":{},"tracks":[]})");
  if (!report.ok()) {
    std::cerr << "FAIL: minimal draft validation failed\\n";
    return 1;
  }

  yacut::editor::EditorConfig cfg{};
  cfg.resource_root = ".";
  cfg.asset_opener = std::make_shared<DummyAssetOpener>();
  cfg.prefer_gpu = false;
  auto ed = yacut::editor::YACutEditor::create(std::move(cfg));
  if (!ed) {
    std::cerr << "FAIL: YACutEditor::create failed\\n";
    return 1;
  }

  const auto backend_status = yacut::register_default_backends(ed.value()->backends());
  if (!backend_status.ok()) {
    std::cerr << "FAIL: register_default_backends failed\\n";
    return 1;
  }

  if (argc >= 2) {
    auto probed = yacut::editor::probe_media(argv[1]);
    if (!probed) {
      std::cerr << "FAIL: probe_media failed\\n";
      return 1;
    }
    std::cout << "probed_width=" << probed.value().width
              << " height=" << probed.value().height << "\\n";
  }

  std::cout << "SDK_SMOKE_OK\\n";
  return 0;
}
"""


def _run(cmd: list[str], env: dict[str, str] | None = None) -> None:
    print("[sdk-smoke] $", " ".join(cmd))
    subprocess.run(cmd, check=True, env=env)


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify installed YACut C++20 SDK via external consumer.")
    parser.add_argument(
        "--sdk-dir",
        type=pathlib.Path,
        required=True,
        help="Installed YACut SDK prefix (contains include/, lib/cmake/YACut/, bin/).",
    )
    parser.add_argument(
        "--sample-media",
        type=pathlib.Path,
        default=REPO_ROOT / "tests" / "data" / "media-720p" / "BigBuckBunny-720p.mp4",
        help="Optional sample media file to probe.",
    )
    args = parser.parse_args()
    sdk_dir = args.sdk_dir.resolve()

    config_file = sdk_dir / "lib" / "cmake" / "YACut" / "YACutConfig.cmake"
    if not config_file.is_file():
        print(f"[sdk-smoke] ERROR: missing {config_file}", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="yacut_sdk_smoke_") as tmp:
        tmp_path = pathlib.Path(tmp)
        src_dir = tmp_path / "src"
        bld_dir = tmp_path / "build"
        src_dir.mkdir(parents=True)
        (src_dir / "CMakeLists.txt").write_text(CONSUMER_CMAKELISTS, encoding="utf-8")
        (src_dir / "main.cpp").write_text(CONSUMER_MAIN_CPP, encoding="utf-8")

        gen_args = ["-G", "Ninja"] if shutil.which("ninja") else []
        _run([
            "cmake",
            "-S", str(src_dir),
            "-B", str(bld_dir),
            *gen_args,
            f"-DCMAKE_PREFIX_PATH={sdk_dir}",
            "-DCMAKE_BUILD_TYPE=Release",
        ])
        _run(["cmake", "--build", str(bld_dir), "-j", "8"])

        exe = bld_dir / ("sdk_smoke.exe" if platform.system() == "Windows" else "sdk_smoke")
        run_env = os.environ.copy()
        if platform.system() == "Windows":
            # Ensure bundled SDK bin/ (libyacut.dll + runtime DLLs) is first on PATH.
            run_env["PATH"] = str(sdk_dir / "bin") + os.pathsep + run_env.get("PATH", "")
        elif platform.system() == "Darwin":
            run_env["DYLD_LIBRARY_PATH"] = str(sdk_dir / "lib")
        else:
            run_env["LD_LIBRARY_PATH"] = str(sdk_dir / "lib")

        cmd = [str(exe)]
        if args.sample_media.is_file():
            cmd.append(str(args.sample_media))
        _run(cmd, env=run_env)

    print("[sdk-smoke] PASS: External C++20 SDK consumer compiled, linked, and ran cleanly.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
