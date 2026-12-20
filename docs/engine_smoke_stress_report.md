# YACut.CLI 引擎全契约冒烟与多线程压力测试报告

- **测试日期**：2026-12-15
- **基线提交**：`master @ 3d60409`（`ISSUE-24` 生命周期审计收口之后）
- **验证环境**：Windows + MSYS2 UCRT64 GCC 16.2.0（`-std=c++20 -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Werror`），覆盖 Debug（`build/host` 无头、`build/preview` 桌面预览）与 Release（`-O2`）三套构建配置。
- **验证结论**：累计 **2,000+ 次冒烟与过载并发用例执行**，挖出并修复 **6 处真实缺陷（3 处引擎生产缺陷 + 3 处 Release `-O2` 暴露的测试/框架 UB）**；修复后三套构建 **0 warning / 0 error**，全量 525 项单元测试 + 35 项引擎冒烟/压力测试 **100% 通过（零失败、零死锁）**。

> **现状更新注记（2026-12-20）**：上述数据保留为 2026-12-15 历史基线快照。当前验证矩阵已进一步扩展至 **Ubuntu 24.04（GCC 13 / Clang 18）** 与 **Windows MSVC `/W4 /WX`** 零告警编译，**ASan + UBSan + LSan**（`tests/lsan.supp`）与 **TSan**（`tests/tsan.supp`）全量回归通过，并新增 **6 个 LibFuzzer 目标**纳入 CI 门禁。

---

## 一、新增测试体系（共 35 个冒烟/压力/契约用例）

在 [tests/CMakeLists.txt](../tests/CMakeLists.txt#L180-L220) 注册独立可执行目标 `yacut_engine_smoke_tests`（同步接入 CTest），复用统一的测试底座与取证机制：

### 1. 共享测试底座与死锁看门狗
- **文件**：[engine_stress_harness.hpp](../tests/support/engine_stress_harness.hpp)
- **`StressSession` 死锁看门狗与取证转储**：
  - 每个用例启动独立看门狗监控线程，超时未退出即向 `stderr` 打印最近 **192 条带毫秒时间戳 + 线程 ID 的轨迹面包屑**、各观察器状态摘要与确定性随机种子，并以退出码 **`99`** 立即终止挂死进程，便于定位与复现；
  - 断言失败时自动转储完整轨迹与种子。
- **调试与复现环境变量**：
  - `YACUT_STRESS_SEED=<seed>`：固定伪随机种子，1:1 复现随机压测与状态机 Fuzz 序列；
  - `YACUT_STRESS_VERBOSE=1`：实时向 `stderr` 输出每一步带时间戳的轨迹日志；
  - `YACUT_STRESS_TIMEOUT_SEC=<N>`：覆盖单用例默认看门狗超时秒数（默认 30~45s）。
- **可观测测试替身**：
  - `StressAssetOpener`：线程安全素材打开器，支持多 `clone()` 并发加载；
  - `ObservingSurface`：支持直通/回读切换、人工呈现延迟、确定性阻塞门（压测排空超时与 `OrphanedSession` 后台收尸）、末帧留存（验证 `FrameRef` 越寿析构）；
  - `ThreadedFakeAudioOutput`：独立硬件拉取线程模拟 WASAPI/CoreAudio 回调契约，实时检测 `NaN`/`Inf` 异常采样并验证 `stop()` 严格排空；
  - `ObservingMetricsSink`：线程安全阶段打点计数器。

### 2. 五组冒烟与压力测试文件（35 个用例）

| 分组文件 | 用例数 | 覆盖范围 |
| :--- | :---: | :--- |
| [engine_smoke_player_test.cpp](../tests/unit/engine_smoke_player_test.cpp) | 8 | 完整播控状态机与自然 EOS/循环、35 步高频中断/取消风暴、Scrub 合并/倒放/跨转场/无 `end_scrub` 直接打断、低槽上限下 `prepare` 与 `seek`/`stop`/`load` 竞态、阻塞超时 `OrphanedSession` 后台收尸、`150ms` 蓝牙音频延迟与静音/音量切换、草稿热重载/回滚/离线素材恢复、移动端 Surface 回收重建与 `Metrics` 替换 |
| [engine_smoke_retarget_clone_test.cpp](../tests/unit/engine_smoke_retarget_clone_test.cpp) | 7 | `Player ↔ Grabber ↔ Exporter` 热切换轮盘、播放/Scrub 中直接热切与导出运行期拒绝切走、`clone()` 三路并发（播/导/抽）、原 Editor 与外部 owner 先销毁后 clone 独立存活、Vulkan 离屏 GPU 直通/回读/`FrameRef` 越寿析构、错误/慢 Surface 与异常路径、15 轮短命创建-播放-立刻销毁风暴 |
| [engine_smoke_export_grab_test.cpp](../tests/unit/engine_smoke_export_grab_test.cpp) | 7 | 导出多时间点取消风暴与零 `.part` 残留、纯视频/纯音频/多轨复合/错误路径 RAII 解绑恢复、导出启动后直接销毁、`Grabber` 随机边界/Contact Sheet/热重载、`ClipSessionManager` 4 线程高竞争、`RealClipDecodeSession` `close()` vs `abort_in_flight()` 真实 FFmpeg 碰撞压测、核心原语（`CoroutineFramePool` / `TimerExecutor` / `SpscAudioRingBuffer`）多线程生命周期压测 |
| [engine_smoke_threading_contract_test.cpp](../tests/unit/engine_smoke_threading_contract_test.cpp) | 7 | 跨线程屏障顺序移交（T1→T2→T3）、4 线程外部互斥锁串行控制面、纯后台线程全生命周期、停机后严格零回调、`Win32` UI 线程 vs 宿主线程及第三非 UI 线程销毁 `DesktopVideoSurface`、`Win32` 窗口 + Vulkan 反复挂载上屏、120 步确定性随机状态机 Fuzz |
| [engine_smoke_adversarial_test.cpp](../tests/unit/engine_smoke_adversarial_test.cpp) | 6 | 播放+后台 clone 导出期高频发布 `EffectParams`、播尾 `duration - 40ms` 循环回卷与空草稿（`duration == 0`）边界、多 FPS（24/30/60/29.97）+ `FillMode` 轮换与跨线程高频 `exporter.snapshot()`、`MediaExtract` 与活跃 Editor 同源并发读写、Win32 Vulkan 活跃播放中途突然 `WM_CLOSE` 关闭窗口、3 线程混合控制面/Retarget/导出取消/Clone 压测 |

---

## 二、压测发现并修复的 6 个真实缺陷

### A. 生产引擎缺陷（3 处）

1. **`ClipSessionManager` `warm_l0 → warm_l1` 并发僵尸会话复活 + `open_cv` 漏唤醒死锁隐患（🔴 高危）**
   - **位置**：[clip_session_manager.cpp](../src/yacut/pipeline/clip_session_manager.cpp#L62-L715)
   - **成因**：
     - `sync_window()` 将已有 `warm_l0` 升级到 `warm_l1` 时未把 `clip_id` 放入 `opening_clips`；升级期间若该条目被并发淘汰并调用 `close()`，提交阶段的 `else` 分支会把**已关闭的旧会话重新插回 `entries`**，导致后续 `acquire_active()` 拿到死会话（首轮压测立即复现 10 次 overlap violation）。
     - 满槽跳过普通预热分支在锁内 `opening_clips.erase()` 后未调用 `open_cv.notify_all()`，存在唤醒丢失死锁风险。
   - **修复**：`warm_l0` 升级与新建统一纳入 `opening_clips` 守卫（且仅在确定执行后插入，由 `PrewarmOpenGuard` 统一释放并 `notify_all()`）；所有驱逐/清理/过户路径均跳过 `is_opening_locked()` 条目；提交阶段 `else` 分支收紧为 `else if (need_new_session)` 彻底杜绝僵尸会话复活。

2. **`DesktopVideoSurface`（Win32）跨线程数据竞争与缺失 `set_fill_mode` 覆写（🟡 中危）**
   - **位置**：[win32_surface.hpp](../src/yacut/platform/windows/win32_surface.hpp#L45-L83)、[win32_surface.cpp](../src/yacut/platform/windows/win32_surface.cpp#L66-L135)
   - **成因**：`use_vulkan_` 与 `presented_` 在呈现线程与宿主/UI 线程之间无锁读写；且未覆写 `hal::VideoSurface::set_fill_mode()` / `fill_mode()`，导致运行期切换填充模式被基类空实现静默吞掉。
   - **修复**：`use_vulkan_`、`presented_`、`fill_mode_` 全部改为 `std::atomic`（`acquire`/`release`），补齐 `set_fill_mode()` / `fill_mode()` 覆写。

3. **`extract_keyframes()` 缺少 `yuv422p` / `yuv444p` 像素格式转换（🟡 中危）**
   - **位置**：[media_extract.cpp](../src/yacut/editor/media_extract.cpp)
   - **成因**：`decoded_yuv_to_bgra()` 仅处理 `yuv420p` 与 `nv12`，遇到 `yuv444p` 素材（如 `tests/data/media/clip-c.mp4`）直接返回 `ErrorCode::unsupported_format`。
   - **修复**：补齐 `yuv422p` / `yuv444p`（BT.709 limited/full Q13）转 BGRA8 路径，与 `ColorNormalizeOp` 保持一致。

### B. Release `-O2` 暴露的测试与框架 UB（3 处）

4. **[test_framework.hpp](../tests/support/test_framework.hpp#L85-L150) 宏悬垂引用 UB**
   - `EXPECT_EQ` / `ASSERT_EQ` / `EXPECT_NE` 原实现 `const auto& ng_lhs = (lhs)` 对 `optional_fn()->field` 绑定临时对象子成员产生悬垂引用（GCC 16 `-O2` 触发 `-Werror=dangling-pointer`）；重构为函数模板 `check_eq` / `check_ne` 保证临时对象存活至完整表达式结束，并在 [test_main.cpp](../tests/support/test_main.cpp#L27) 补 `std::fflush(stdout)`。
5. **[audio_pipeline_test.cpp](../tests/unit/audio_pipeline_test.cpp#L71-L280) 懒协程悬垂引用 UB**
   - `make_constant_audio` 与 `pull_two`/`pull_one` 按 `const AudioRequest&` 绑定临时值进懒协程，`-O2` 下栈槽复用触发 `std::bad_alloc`；改为按值传递 `AudioRequest`（已核对生产侧 `audio_pipeline.cpp` 为按值传递无此问题）。
6. **[packet_prefetch_test.cpp](../tests/unit/packet_prefetch_test.cpp#L669-L678) 临时带捕获 lambda 协程 UB**
   - `DestroyWhileSeekQueuedSkipsSourceSeek` 中 `core::dispatch_on(io_pool, [&]() -> Task<void> { ... }())` 临时闭包在挂起返回后即销毁，`-O2` 触发悬垂访问崩溃；改为无捕获 lambda 显式按协程参数传参，并已全仓审计 `src/` 与 `tests/` 确认无同类遗漏。

---

## 三、压测与回归结果汇总

| 阶段 | 构建配置 | 执行规模 | 结果 |
| :--- | :--- | :--- | :--- |
| **Wave 1** | Debug (`build/preview`，含 Win32 + Vulkan + FFmpeg) | 单进程连续 10 轮 × 29 用例（不同随机种子） | **290 / 290 通过**（0 失败 / 0 超时） |
| **Wave 2** | Debug (`build/preview`) | **3 进程并行过载** × 5 轮 × 35 用例 | **525 / 525 通过**（0 失败 / 0 超时） |
| **Wave 3** | **Release `-O2`**（GCC 16.2，`-Werror`） | 全量单测 525 + **4 进程并行过载** × 8 轮 × 35 用例 | **525/525 + 1,120/1,120 通过**（0 失败 / 0 超时） |
| **最终全量回归** | Release `-O2` + `build/host` + `build/preview` | 三套构建全量 `yacut_unit_tests` + `yacut_engine_smoke_tests` | **全部 0 warning / 0 error，525 + 35 全绿** |

---

## 四、快速复跑命令示例

```powershell
# 运行全部 35 项冒烟与压力测试
.\build\preview\tests\yacut_engine_smoke_tests.exe

# 按子串过滤运行单组用例并开启详细轨迹日志
$env:YACUT_STRESS_VERBOSE = '1'
.\build\preview\tests\yacut_engine_smoke_tests.exe EngineSmokeThreading

# 用指定种子 1:1 复现随机压测
$env:YACUT_STRESS_SEED = '9031337'
.\build\preview\tests\yacut_engine_smoke_tests.exe DeterministicSeededRandomStateMachineFuzz
```
