// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

import nativeYacut, { NativeExportSnapshot } from 'libyacut_napi.so';
import {
  YACutClipBounds,
  YACutEditorConfig,
  YACutEditorTarget,
  YACutError,
  YACutErrorCode,
  YACutExportCheckpoint,
  YACutExportConfig,
  YACutExportPresetInfo,
  YACutExportSnapshot,
  YACutExportState,
  YACutFillMode,
  YACutGrabFormat,
  YACutGrabOptions,
  YACutMediaInfo,
  YACutMediaKind,
  YACutPerfMetric,
  YACutPlaybackSnapshot,
  YACutPlayerConfig,
  YACutPlayerState,
  YACutRawBgraFrame,
  YACutRuntimeEvent,
  YACutRuntimeEventKind,
  YACutScrubAccuracy,
  YACutSuspendLevel
} from './YACutTypes';

/**
 * Preview playback control plane (mirrors Android `YACutPlayer` & iOS `YACutPlayer`).
 */
export class YACutPlayer {
  private readonly editor: YACutEditor;

  constructor(editor: YACutEditor) {
    this.editor = editor;
  }

  prepare(positionMs: number = -1.0, waitReady: boolean = true): void {
    nativeYacut.playerPrepare(this.editor.requireHandle(), positionMs, waitReady);
  }

  play(): void {
    nativeYacut.playerPlay(this.editor.requireHandle());
  }

  pause(): void {
    nativeYacut.playerPause(this.editor.requireHandle());
  }

  stop(): void {
    nativeYacut.playerStop(this.editor.requireHandle());
  }

  seek(ms: number): void {
    nativeYacut.playerSeek(this.editor.requireHandle(), ms);
  }

  beginScrub(): void {
    nativeYacut.playerBeginScrub(this.editor.requireHandle());
  }

  scrub(ms: number, accuracy: YACutScrubAccuracy = YACutScrubAccuracy.AUTO_VELOCITY): void {
    nativeYacut.playerScrub(this.editor.requireHandle(), ms, accuracy);
  }

  endScrub(finalPositionMs?: number): void {
    nativeYacut.playerEndScrub(this.editor.requireHandle(), finalPositionMs);
  }

  setLooping(loop: boolean): void {
    nativeYacut.playerSetLooping(this.editor.requireHandle(), loop);
  }

  setVolume(volume: number): void {
    nativeYacut.playerSetVolume(this.editor.requireHandle(), volume);
  }

  setMuted(muted: boolean): void {
    nativeYacut.playerSetMuted(this.editor.requireHandle(), muted);
  }

  setProgressListener(listener: ((snapshot: YACutPlaybackSnapshot) => void) | null): void {
    const h = this.editor.nativeHandle;
    if (h === 0) {
      return;
    }
    if (listener === null) {
      nativeYacut.playerSetProgressCallback(h, null);
      return;
    }
    nativeYacut.playerSetProgressCallback(h, (raw) => {
      listener({
        state: raw.state as YACutPlayerState,
        playheadMs: raw.playheadMs,
        durationMs: raw.durationMs,
        progress: raw.progress,
        speed: raw.speed,
        epoch: raw.epoch,
        looping: raw.looping,
        volume: raw.volume,
        muted: raw.muted,
        presentedFrames: raw.presentedFrames,
        droppedFrames: raw.droppedFrames,
        lastError: raw.lastError as YACutErrorCode
      });
    });
  }

  get snapshot(): YACutPlaybackSnapshot {
    const h = this.editor.nativeHandle;
    const raw = nativeYacut.playerSnapshot(h);
    return {
      state: raw.state as YACutPlayerState,
      playheadMs: raw.playheadMs,
      durationMs: raw.durationMs,
      progress: raw.progress,
      speed: raw.speed,
      epoch: raw.epoch,
      looping: raw.looping,
      volume: raw.volume,
      muted: raw.muted,
      presentedFrames: raw.presentedFrames,
      droppedFrames: raw.droppedFrames,
      lastError: raw.lastError as YACutErrorCode
    };
  }

  get isLooping(): boolean {
    const h = this.editor.nativeHandle;
    return h !== 0 && nativeYacut.playerIsLooping(h);
  }

  get durationMs(): number {
    const h = this.editor.nativeHandle;
    return h !== 0 ? nativeYacut.playerDurationMs(h) : 0;
  }

  get isActive(): boolean {
    const h = this.editor.nativeHandle;
    return h !== 0 && nativeYacut.playerIsActive(h);
  }

  get isSilentAudioFallback(): boolean {
    const h = this.editor.nativeHandle;
    return h !== 0 && nativeYacut.playerIsSilentAudioFallback(h);
  }
}

/**
 * Offline export control plane (mirrors Android `YACutExporter` & iOS `YACutExporter`).
 */
export class YACutExporter {
  private readonly editor: YACutEditor;

  constructor(editor: YACutEditor) {
    this.editor = editor;
  }

  setProgressListener(listener: ((snapshot: YACutExportSnapshot) => void) | null): void {
    const h = this.editor.nativeHandle;
    if (h === 0) {
      return;
    }
    if (listener === null) {
      nativeYacut.exporterSetProgressCallback(h, null);
      return;
    }
    nativeYacut.exporterSetProgressCallback(h, (raw) => {
      listener({
        state: raw.state as YACutExportState,
        progress: raw.progress,
        exportedPtsMs: raw.exportedPtsMs,
        exportDurationMs: raw.exportDurationMs,
        draftDurationMs: raw.draftDurationMs,
        committedFrames: raw.committedFrames,
        totalFrames: raw.totalFrames,
        bytesWritten: raw.bytesWritten,
        activeVideoBackend: raw.activeVideoBackend,
        activeAudioBackend: raw.activeAudioBackend,
        errorCode: raw.errorCode as YACutErrorCode,
        errorMessage: raw.errorMessage
      });
    });
  }

  start(onProgress?: ((snapshot: YACutExportSnapshot) => void) | null): void {
    const cb = onProgress
      ? (raw: NativeExportSnapshot): void => {
          onProgress({
            state: raw.state as YACutExportState,
            progress: raw.progress,
            exportedPtsMs: raw.exportedPtsMs,
            exportDurationMs: raw.exportDurationMs,
            draftDurationMs: raw.draftDurationMs,
            committedFrames: raw.committedFrames,
            totalFrames: raw.totalFrames,
            bytesWritten: raw.bytesWritten,
            activeVideoBackend: raw.activeVideoBackend,
            activeAudioBackend: raw.activeAudioBackend,
            errorCode: raw.errorCode as YACutErrorCode,
            errorMessage: raw.errorMessage
          });
        }
      : null;
    nativeYacut.exporterStart(this.editor.requireHandle(), cb);
  }

  pauseAndCheckpoint(): YACutExportCheckpoint {
    return nativeYacut.exporterPauseAndCheckpoint(this.editor.requireHandle());
  }

  startFromCheckpoint(
    checkpoint: YACutExportCheckpoint,
    onProgress?: ((snapshot: YACutExportSnapshot) => void) | null
  ): void {
    const cb = onProgress
      ? (raw: NativeExportSnapshot): void => {
          onProgress({
            state: raw.state as YACutExportState,
            progress: raw.progress,
            exportedPtsMs: raw.exportedPtsMs,
            exportDurationMs: raw.exportDurationMs,
            draftDurationMs: raw.draftDurationMs,
            committedFrames: raw.committedFrames,
            totalFrames: raw.totalFrames,
            bytesWritten: raw.bytesWritten,
            activeVideoBackend: raw.activeVideoBackend,
            activeAudioBackend: raw.activeAudioBackend,
            errorCode: raw.errorCode as YACutErrorCode,
            errorMessage: raw.errorMessage
          });
        }
      : null;
    nativeYacut.exporterStartFromCheckpoint(this.editor.requireHandle(), checkpoint.rawJson, cb);
  }

  cancel(): void {
    nativeYacut.exporterCancel(this.editor.requireHandle());
  }

  waitForCompletion(): void {
    nativeYacut.exporterWait(this.editor.requireHandle());
  }

  get snapshot(): YACutExportSnapshot {
    const raw = nativeYacut.exporterSnapshot(this.editor.nativeHandle);
    return {
      state: raw.state as YACutExportState,
      progress: raw.progress,
      exportedPtsMs: raw.exportedPtsMs,
      exportDurationMs: raw.exportDurationMs,
      draftDurationMs: raw.draftDurationMs,
      committedFrames: raw.committedFrames,
      totalFrames: raw.totalFrames,
      bytesWritten: raw.bytesWritten,
      activeVideoBackend: raw.activeVideoBackend,
      activeAudioBackend: raw.activeAudioBackend,
      errorCode: raw.errorCode as YACutErrorCode,
      errorMessage: raw.errorMessage
    };
  }

  get isActive(): boolean {
    const h = this.editor.nativeHandle;
    return h !== 0 && nativeYacut.exporterIsActive(h);
  }

  get isRunning(): boolean {
    const h = this.editor.nativeHandle;
    return h !== 0 && nativeYacut.exporterIsRunning(h);
  }

  static checkpointFromJson(json: string): YACutExportCheckpoint {
    return nativeYacut.checkpointFromJson(json);
  }

  static discardCheckpoint(checkpoint: YACutExportCheckpoint): void {
    nativeYacut.discardCheckpoint(checkpoint.rawJson);
  }
}

/**
 * Timeline frame-grabber control plane (mirrors Android `YACutGrabber` & iOS `YACutGrabber`).
 */
export class YACutGrabber {
  private readonly editor: YACutEditor;

  constructor(editor: YACutEditor) {
    this.editor = editor;
  }

  get isActive(): boolean {
    const h = this.editor.nativeHandle;
    return h !== 0 && nativeYacut.grabberIsActive(h);
  }

  get isBatchRunning(): boolean {
    const h = this.editor.nativeHandle;
    return h !== 0 && nativeYacut.grabberIsBatchRunning(h);
  }

  grabBgra(ptsMs: number, options?: YACutGrabOptions): YACutRawBgraFrame {
    return nativeYacut.grabberGrabBgra(this.editor.requireHandle(), ptsMs, options);
  }

  saveFrame(
    ptsMs: number,
    outputPath: string,
    format: YACutGrabFormat = YACutGrabFormat.PNG,
    quality: number = 90,
    options?: YACutGrabOptions
  ): void {
    nativeYacut.grabberSaveFrame(
      this.editor.requireHandle(),
      ptsMs,
      outputPath,
      format,
      quality,
      options
    );
  }

  saveContactSheet(
    outputPath: string,
    columns: number = 4,
    rows: number = 4,
    cellWidth: number = 320,
    drawTimecode: boolean = true
  ): void {
    nativeYacut.grabberSaveContactSheet(
      this.editor.requireHandle(),
      outputPath,
      columns,
      rows,
      cellWidth,
      drawTimecode
    );
  }

  cancelBatch(): void {
    nativeYacut.grabberCancelBatch(this.editor.requireHandle());
  }

  waitBatch(): void {
    nativeYacut.grabberWaitBatch(this.editor.requireHandle());
  }
}

/**
 * Static media probing & export preset discovery helpers.
 */
export class YACutMediaProbe {
  static get sdkVersion(): string {
    return nativeYacut.sdkVersion();
  }

  static probe(path: string): YACutMediaInfo {
    const raw = nativeYacut.probeMedia(path);
    return {
      kind: raw.kind as YACutMediaKind,
      containerFormat: raw.containerFormat,
      fileSizeBytes: raw.fileSizeBytes,
      bitrateBps: raw.bitrateBps,
      durationMs: raw.durationMs,
      width: raw.width,
      height: raw.height,
      fpsNum: raw.fpsNum,
      fpsDen: raw.fpsDen,
      hasVideo: raw.hasVideo,
      hasAudio: raw.hasAudio,
      hasSubtitles: raw.hasSubtitles,
      videoCodec: raw.videoCodec,
      audioCodec: raw.audioCodec,
      audioSampleRate: raw.audioSampleRate,
      audioChannels: raw.audioChannels,
      isHdr: raw.isHdr,
      rotationCw: raw.rotationCw
    };
  }

  static exportPresets(): YACutExportPresetInfo[] {
    return nativeYacut.listExportPresets();
  }
}

/**
 * Top-level YACut Editor controller for HarmonyOS NEXT (API 12+).
 * Mirrors Android `YACutEditor` and iOS `YACutEditor` with XComponent surface binding.
 */
export class YACutEditor {
  private handleValue: number;

  readonly player: YACutPlayer;
  readonly exporter: YACutExporter;
  readonly grabber: YACutGrabber;

  private constructor(handle: number) {
    this.handleValue = handle;
    this.player = new YACutPlayer(this);
    this.exporter = new YACutExporter(this);
    this.grabber = new YACutGrabber(this);
  }

  static create(config?: YACutEditorConfig): YACutEditor {
    const h = nativeYacut.editorCreate(config);
    return new YACutEditor(h);
  }

  get nativeHandle(): number {
    return this.handleValue;
  }

  get isClosed(): boolean {
    return this.handleValue === 0;
  }

  requireHandle(): number {
    if (this.handleValue === 0) {
      throw new YACutError(YACutErrorCode.NOT_READY, 'YACutEditor has been closed');
    }
    return this.handleValue;
  }

  // ---- Draft & Hot-Update ----

  load(draftJson: string): string[] {
    if (draftJson.length === 0) {
      throw new YACutError(YACutErrorCode.INVALID_ARGUMENT, 'Draft JSON is empty');
    }
    return nativeYacut.editorLoad(this.requireHandle(), draftJson);
  }

  updateParams(patchJson: string): void {
    if (patchJson.length === 0) {
      throw new YACutError(YACutErrorCode.INVALID_ARGUMENT, 'Params patch JSON is empty');
    }
    nativeYacut.editorUpdateParams(this.requireHandle(), patchJson);
  }

  registerEffectPackage(packageId: string, localPath: string): void {
    nativeYacut.editorRegisterEffectPackage(this.requireHandle(), packageId, localPath);
  }

  unregisterEffectPackage(packageId: string): void {
    if (this.handleValue !== 0) {
      nativeYacut.editorUnregisterEffectPackage(this.handleValue, packageId);
    }
  }

  cloneEditor(): YACutEditor {
    const clonedHandle = nativeYacut.editorClone(this.requireHandle());
    return new YACutEditor(clonedHandle);
  }

  // ---- Read-Only Metadata ----

  get isLoaded(): boolean {
    return this.handleValue !== 0 && nativeYacut.editorIsLoaded(this.handleValue);
  }

  get durationMs(): number {
    return this.handleValue !== 0 ? nativeYacut.editorDurationMs(this.handleValue) : 0;
  }

  get canvasWidth(): number {
    return this.handleValue !== 0 ? nativeYacut.editorCanvasWidth(this.handleValue) : 0;
  }

  get canvasHeight(): number {
    return this.handleValue !== 0 ? nativeYacut.editorCanvasHeight(this.handleValue) : 0;
  }

  get fpsNum(): number {
    return this.handleValue !== 0 ? nativeYacut.editorFpsNum(this.handleValue) : 30;
  }

  get fpsDen(): number {
    return this.handleValue !== 0 ? nativeYacut.editorFpsDen(this.handleValue) : 1;
  }

  get warnings(): string[] {
    return this.handleValue !== 0 ? nativeYacut.editorWarnings(this.handleValue) : [];
  }

  get currentTarget(): YACutEditorTarget {
    return this.handleValue !== 0
      ? (nativeYacut.editorCurrentTarget(this.handleValue) as YACutEditorTarget)
      : YACutEditorTarget.NONE;
  }

  get usingGpuRenderer(): boolean {
    return this.handleValue !== 0 && nativeYacut.editorUsingGpuRenderer(this.handleValue);
  }

  get usingVulkanSurface(): boolean {
    return this.handleValue !== 0 && nativeYacut.editorUsingVulkanSurface(this.handleValue);
  }

  get presentedFrames(): number {
    return this.handleValue !== 0 ? nativeYacut.editorPresentedFrames(this.handleValue) : 0;
  }

  // ---- Geometry Hit-Test & Debug Plan Dump ----

  hitTest(ms: number, normX: number, normY: number): YACutClipBounds | null {
    return this.handleValue !== 0
      ? nativeYacut.editorHitTest(this.handleValue, ms, normX, normY)
      : null;
  }

  queryLayerBounds(ms: number): YACutClipBounds[] {
    return this.handleValue !== 0 ? nativeYacut.editorQueryLayerBounds(this.handleValue, ms) : [];
  }

  dumpPlan(ms?: number): string {
    return this.handleValue !== 0 ? nativeYacut.editorDumpPlan(this.handleValue, ms) : '';
  }

  // ---- Target Attachment / Retargeting / Lifecycle ----

  attachPlayer(
    surfaceId: string,
    width: number = 0,
    height: number = 0,
    config?: YACutPlayerConfig
  ): void {
    nativeYacut.editorAttachPlayer(this.requireHandle(), false, surfaceId, width, height, config);
  }

  retargetToPlayer(
    surfaceId: string,
    width: number = 0,
    height: number = 0,
    config?: YACutPlayerConfig
  ): void {
    nativeYacut.editorAttachPlayer(this.requireHandle(), true, surfaceId, width, height, config);
  }

  attachExporter(config: YACutExportConfig): void {
    nativeYacut.editorAttachExporter(this.requireHandle(), false, config);
  }

  retargetToExporter(config: YACutExportConfig): void {
    nativeYacut.editorAttachExporter(this.requireHandle(), true, config);
  }

  attachGrabber(preferredImageEncoder?: string): void {
    nativeYacut.editorAttachGrabber(this.requireHandle(), false, preferredImageEncoder);
  }

  retargetToGrabber(preferredImageEncoder?: string): void {
    nativeYacut.editorAttachGrabber(this.requireHandle(), true, preferredImageEncoder);
  }

  detachTarget(): void {
    nativeYacut.editorDetachTarget(this.requireHandle());
  }

  releaseResources(): void {
    if (this.handleValue !== 0) {
      nativeYacut.editorReleaseResources(this.handleValue);
    }
  }

  suspend(level: YACutSuspendLevel = YACutSuspendLevel.LIGHT): void {
    nativeYacut.editorSuspend(this.requireHandle(), level);
  }

  resumePlayer(
    surfaceId: string,
    width: number = 0,
    height: number = 0,
    config?: YACutPlayerConfig,
    resumePlayback: boolean = true
  ): void {
    nativeYacut.editorResumePlayer(
      this.requireHandle(),
      surfaceId,
      width,
      height,
      config,
      resumePlayback
    );
  }

  replaceSurface(surfaceId: string | null, width: number = 0, height: number = 0): void {
    nativeYacut.editorReplaceSurface(this.requireHandle(), surfaceId, width, height);
  }

  resizeSurface(width: number, height: number): void {
    if (this.handleValue !== 0) {
      nativeYacut.editorResizeSurface(this.handleValue, width, height);
    }
  }

  setSurfaceFillMode(fillMode: YACutFillMode): void {
    if (this.handleValue !== 0) {
      nativeYacut.editorSetSurfaceFillMode(this.handleValue, fillMode);
    }
  }

  setBackgrounded(backgrounded: boolean): void {
    if (this.handleValue !== 0) {
      nativeYacut.editorSetBackgrounded(this.handleValue, backgrounded);
    }
  }

  trimMemory(): void {
    if (this.handleValue !== 0) {
      nativeYacut.editorTrimMemory(this.handleValue);
    }
  }

  setRuntimeEventListener(listener: ((event: YACutRuntimeEvent) => void) | null): void {
    if (this.handleValue === 0) {
      return;
    }
    if (listener === null) {
      nativeYacut.editorSetRuntimeEventCallback(this.handleValue, null);
      return;
    }
    nativeYacut.editorSetRuntimeEventCallback(this.handleValue, (raw) => {
      listener({
        kind: raw.kind as YACutRuntimeEventKind,
        errorCode: raw.errorCode as YACutErrorCode,
        message: raw.message
      });
    });
  }

  setPerfMetricsEnabled(enabled: boolean): void {
    if (this.handleValue !== 0) {
      nativeYacut.editorSetPerfMetricsEnabled(this.handleValue, enabled);
    }
  }

  pollPerfMetrics(): YACutPerfMetric[] {
    return this.handleValue !== 0 ? nativeYacut.editorPollPerfMetrics(this.handleValue) : [];
  }

  close(): void {
    const h = this.handleValue;
    this.handleValue = 0;
    if (h !== 0) {
      nativeYacut.editorClose(h);
    }
  }
}
