// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import { common } from '@kit.AbilityKit';
import {
  YACutCliCancelToken,
  YACutCliSession,
  YACutEditor,
  YACutExportSnapshot,
  YACutExportState,
  YACutFillMode,
  YACutMediaProbe,
  YACutPlaybackSnapshot,
  YACutPlayerState,
  YACutSuspendLevel
} from '@yacut/sdk';

const SAMPLE_SOLID_DRAFT = JSON.stringify({
  version: '1.0',
  canvas: { width: 1280, height: 720, fps: 30 },
  tracks: [
    {
      id: 'track_v1',
      type: 'video',
      clips: [
        {
          id: 'clip_solid_1',
          type: 'solid',
          color: '#1E88E5',
          start_ms: 0,
          duration_ms: 5000
        }
      ]
    }
  ]
});

@Entry
@Component
struct Index {
  private readonly surfaceId: string = 'yacut_preview_surface';
  private editor: YACutEditor | null = null;
  private cliSession: YACutCliSession | null = null;
  private cliCancelToken: YACutCliCancelToken | null = null;
  private surfaceReady: boolean = false;
  private filesDir: string = '.';

  @State sdkVersionText: string = '';
  @State rendererBadge: string = 'Init...';
  @State isPlaying: boolean = false;
  @State playheadMs: number = 0;
  @State durationMs: number = 5000;
  @State exportStatus: string = 'Idle';
  @State exportProgress: number = 0;
  @State cliCommand: string = 'info --json';
  @State cliOutput: string = 'Ready. Tap "Run CLI" to execute an embedded YACut CLI command.';
  @State cliRunning: boolean = false;

  private readonly onForegroundCb = (): void => {
    if (this.editor === null || !this.surfaceReady) {
      return;
    }
    try {
      this.editor.setBackgrounded(false);
      this.editor.resumePlayer(this.surfaceId, 0, 0, undefined, false);
    } catch (_err) {
      // Surface may still be recreating; XComponent onLoad will re-attach.
    }
  };

  private readonly onBackgroundCb = (): void => {
    if (this.editor === null) {
      return;
    }
    try {
      this.editor.setBackgrounded(true);
      this.editor.suspend(YACutSuspendLevel.LIGHT);
      this.isPlaying = false;
    } catch (_err) {
      // Ignore suspend error during teardown.
    }
  };

  private readonly onDestroyCb = (): void => {
    this.releaseEngine();
  };

  aboutToAppear(): void {
    const ctx = getContext(this) as common.UIAbilityContext;
    this.filesDir = ctx.filesDir;
    ctx.eventHub.on('yacut:foreground', this.onForegroundCb);
    ctx.eventHub.on('yacut:background', this.onBackgroundCb);
    ctx.eventHub.on('yacut:destroy', this.onDestroyCb);

    try {
      this.sdkVersionText = YACutMediaProbe.sdkVersion;
    } catch (_err) {
      this.sdkVersionText = 'N/A';
    }

    this.cliSession = YACutCliSession.create({
      workingDir: this.filesDir,
      sandboxRoot: this.filesDir,
      defaultJson: true
    });
  }

  aboutToDisappear(): void {
    const ctx = getContext(this) as common.UIAbilityContext;
    ctx.eventHub.off('yacut:foreground', this.onForegroundCb);
    ctx.eventHub.off('yacut:background', this.onBackgroundCb);
    ctx.eventHub.off('yacut:destroy', this.onDestroyCb);
    this.releaseEngine();
  }

  private initEditorAndAttach(): void {
    try {
      if (this.editor === null) {
        this.editor = YACutEditor.create({
          resourceRoot: this.filesDir,
          fpsNum: 30,
          fpsDen: 1,
          preferGpu: true,
          enableMetrics: true
        });
        this.editor.load(SAMPLE_SOLID_DRAFT);
        this.durationMs = Math.max(1, this.editor.durationMs);
        this.editor.player.setProgressListener((snap: YACutPlaybackSnapshot) => {
          this.playheadMs = snap.playheadMs;
          this.durationMs = Math.max(1, snap.durationMs);
          this.isPlaying = snap.state === YACutPlayerState.PLAYING;
        });
      }
      this.editor.attachPlayer(this.surfaceId, 0, 0, {
        fillMode: YACutFillMode.ASPECT_FIT,
        loop: true,
        enableAudio: true,
        allowSilentAudioFallback: true
      });
      this.editor.player.prepare(0, true);
      const gpu = this.editor.usingGpuRenderer ? 'GPU' : 'CPU';
      const vk = this.editor.usingVulkanSurface ? 'Vulkan' : 'Blit';
      this.rendererBadge = `${gpu} / ${vk}`;
    } catch (err) {
      this.rendererBadge = `Error: ${(err as Error).message}`;
    }
  }

  private releaseEngine(): void {
    if (this.cliCancelToken !== null) {
      this.cliCancelToken.cancel();
      this.cliCancelToken = null;
    }
    if (this.cliSession !== null) {
      this.cliSession.close();
      this.cliSession = null;
    }
    if (this.editor !== null) {
      this.editor.close();
      this.editor = null;
    }
  }

  private togglePlayPause(): void {
    if (this.editor === null) {
      return;
    }
    try {
      if (this.isPlaying) {
        this.editor.player.pause();
        this.isPlaying = false;
      } else {
        this.editor.player.play();
        this.isPlaying = true;
      }
    } catch (err) {
      this.rendererBadge = `Play error: ${(err as Error).message}`;
    }
  }

  private seekTo(ms: number): void {
    if (this.editor === null) {
      return;
    }
    this.playheadMs = ms;
    try {
      this.editor.player.seek(ms);
    } catch (_err) {
      // Ignore transient seek errors while paused/unready.
    }
  }

  private startExport(): void {
    if (this.editor === null) {
      return;
    }
    try {
      const exportEditor = this.editor.cloneEditor();
      const outPath = `${this.filesDir}/yacut_demo_export.mp4`;
      exportEditor.attachExporter({
        outputPath: outPath,
        presetName: 'web_720p',
        preferHardware: true,
        fastStart: true
      });
      this.exportStatus = 'Exporting...';
      this.exportProgress = 0;
      exportEditor.exporter.start((snap: YACutExportSnapshot) => {
        this.exportProgress = Math.round(snap.progress * 100);
        if (snap.state === YACutExportState.COMPLETED) {
          this.exportStatus = `Done -> ${outPath}`;
          exportEditor.close();
        } else if (snap.state === YACutExportState.FAILED) {
          this.exportStatus = `Failed: ${snap.errorMessage ?? 'unknown'}`;
          exportEditor.close();
        } else if (snap.state === YACutExportState.CANCELLED) {
          this.exportStatus = 'Cancelled';
          exportEditor.close();
        }
      });
    } catch (err) {
      this.exportStatus = `Export error: ${(err as Error).message}`;
    }
  }

  private async runCliCommand(): Promise<void> {
    if (this.cliSession === null || this.cliRunning) {
      return;
    }
    this.cliRunning = true;
    this.cliOutput = '';
    const token = new YACutCliCancelToken();
    this.cliCancelToken = token;
    try {
      const res = await this.cliSession.executeAsync(this.cliCommand, {
        cancelToken: token,
        onStdout: (chunk: string) => {
          this.cliOutput += chunk;
        },
        onStderr: (chunk: string) => {
          this.cliOutput += `[stderr] ${chunk}`;
        }
      });
      if (this.cliOutput.length === 0) {
        this.cliOutput = res.stdoutText || res.stderrText || `Exit code: ${res.exitCode}`;
      }
    } catch (err) {
      this.cliOutput = `CLI exception: ${(err as Error).message}`;
    } finally {
      this.cliCancelToken = null;
      this.cliRunning = false;
    }
  }

  build() {
    Column({ space: 12 }) {
      Row() {
        Text(`YACut OHOS Preview (${this.sdkVersionText})`)
          .fontSize(16)
          .fontWeight(FontWeight.Bold)
          .fontColor('#FFFFFF')
        Blank()
        Text(this.rendererBadge)
          .fontSize(12)
          .fontColor('#80CBC4')
      }
      .width('100%')
      .padding({ left: 12, right: 12, top: 8 })

      // Native XComponent surface bound to yacut::platform::ohos::OhosVideoSurface
      XComponent({
        id: this.surfaceId,
        type: XComponentType.SURFACE,
        libraryname: 'yacut_napi'
      })
        .onLoad(() => {
          this.surfaceReady = true;
          this.initEditorAndAttach();
        })
        .onDestroy(() => {
          this.surfaceReady = false;
        })
        .width('100%')
        .height(240)
        .backgroundColor('#000000')

      // Playback controls & seek bar
      Row({ space: 10 }) {
        Button(this.isPlaying ? 'Pause' : 'Play')
          .onClick(() => this.togglePlayPause())
        Slider({
          value: this.playheadMs,
          min: 0,
          max: this.durationMs,
          step: 33
        })
          .layoutWeight(1)
          .onChange((val: number, mode: SliderChangeMode) => {
            if (mode === SliderChangeMode.End || mode === SliderChangeMode.Moving) {
              this.seekTo(val);
            }
          })
        Text(`${(this.playheadMs / 1000).toFixed(1)}s`)
          .fontSize(12)
          .fontColor('#CCCCCC')
      }
      .width('100%')
      .padding({ left: 12, right: 12 })

      // Export demo bar
      Row({ space: 10 }) {
        Button('Export 720p')
          .onClick(() => this.startExport())
        Text(`${this.exportStatus} (${this.exportProgress}%)`)
          .fontSize(12)
          .fontColor('#E0E0E0')
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .width('100%')
      .padding({ left: 12, right: 12 })

      // Embedded CLI runner panel
      Column({ space: 8 }) {
        Row({ space: 8 }) {
          TextInput({ text: this.cliCommand, placeholder: 'Enter YACut CLI command...' })
            .layoutWeight(1)
            .fontColor('#FFFFFF')
            .backgroundColor('#24242C')
            .onChange((val: string) => {
              this.cliCommand = val;
            })
          Button(this.cliRunning ? 'Cancel' : 'Run CLI')
            .onClick(() => {
              if (this.cliRunning) {
                this.cliCancelToken?.cancel();
              } else {
                this.runCliCommand();
              }
            })
        }
        .width('100%')

        Scroll() {
          Text(this.cliOutput)
            .fontSize(11)
            .fontFamily('monospace')
            .fontColor('#C5E1A5')
            .width('100%')
        }
        .width('100%')
        .height(140)
        .padding(8)
        .backgroundColor('#18181F')
        .borderRadius(6)
      }
      .width('100%')
      .padding({ left: 12, right: 12 })
    }
    .width('100%')
    .height('100%')
    .backgroundColor('#121216')
  }
}
