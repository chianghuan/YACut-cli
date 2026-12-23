// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

export interface NativeEditorConfig {
  resourceRoot?: string;
  fpsNum?: number;
  fpsDen?: number;
  preferGpu?: boolean;
  workingPrecision?: number;
  workingColorSpace?: number;
  decodeSessionSoftLimit?: number;
  enableMetrics?: boolean;
}

export interface NativePlayerConfig {
  fpsNum?: number;
  fpsDen?: number;
  loop?: boolean;
  initialVolume?: number;
  initialMuted?: boolean;
  fillMode?: number;
  previewScale?: number;
  enableAudio?: boolean;
  allowSilentAudioFallback?: boolean;
}

export interface NativeExportConfig {
  outputPath: string;
  presetName?: string;
  containerFormat?: string;
  fpsNum?: number;
  fpsDen?: number;
  width?: number;
  height?: number;
  bitrateBps?: number;
  inMs?: number;
  outMs?: number;
  videoEnabled?: boolean;
  audioEnabled?: boolean;
  preferHardware?: boolean;
  fastStart?: boolean;
}

export interface NativeGrabOptions {
  width?: number;
  height?: number;
  fillMode?: number;
  alignEven?: boolean;
  keyframeOnly?: boolean;
}

export interface NativeRawBgraFrame {
  width: number;
  height: number;
  stride: number;
  ptsMs: number;
  actualPtsMs: number;
  pixels: ArrayBuffer;
}

export interface NativeClipBounds {
  trackId: string;
  clipId: string;
  layer: number;
  normX: number;
  normY: number;
  normWidth: number;
  normHeight: number;
}

export interface NativePerfMetric {
  name: string;
  p50Ms: number;
  p95Ms: number;
  sampleCount: number;
  hasPresent: boolean;
  presentP50Ms: number;
  presentP95Ms: number;
}

export interface NativeRuntimeEvent {
  kind: number;
  errorCode: number;
  message: string;
}

export interface NativePlaybackSnapshot {
  state: number;
  playheadMs: number;
  durationMs: number;
  progress: number;
  speed: number;
  epoch: number;
  looping: boolean;
  volume: number;
  muted: boolean;
  presentedFrames: number;
  droppedFrames: number;
  lastError: number;
}

export interface NativeExportSnapshot {
  state: number;
  progress: number;
  exportedPtsMs: number;
  exportDurationMs: number;
  draftDurationMs: number;
  committedFrames: number;
  totalFrames: number;
  bytesWritten: number;
  activeVideoBackend: string;
  activeAudioBackend: string;
  errorCode: number;
  errorMessage?: string;
}

export interface NativeExportCheckpoint {
  schemaVersion: number;
  outputPath: string;
  stagingDir: string;
  draftFingerprint: string;
  nextVideoFrameIndex: number;
  totalVideoFrames: number;
  nextAudioSample: number;
  audioPcmFrames: number;
  hasMeasuredLufs: boolean;
  measuredLufs: number;
  segmentPaths: string[];
  exportInMs: number;
  exportOutMs: number;
  isValid: boolean;
  rawJson: string;
}

export interface NativeMediaInfo {
  kind: number;
  containerFormat: string;
  fileSizeBytes: number;
  bitrateBps: number;
  durationMs: number;
  width: number;
  height: number;
  fpsNum: number;
  fpsDen: number;
  hasVideo: boolean;
  hasAudio: boolean;
  hasSubtitles: boolean;
  videoCodec: string;
  audioCodec: string;
  audioSampleRate: number;
  audioChannels: number;
  isHdr: boolean;
  rotationCw: number;
}

export interface NativeExportPresetInfo {
  id: string;
  label: string;
  group: string;
  description: string;
  containerFormat: string;
  width: number;
  height: number;
  videoBitrateBps: number;
  audioBitrateBps: number;
  targetLufs?: number;
}

export interface NativeCliSessionConfig {
  workingDir?: string;
  sandboxRoot?: string;
  defaultJson?: boolean;
}

export interface NativeCliResult {
  exitCode: number;
  stdoutText: string;
  stderrText: string;
}

// Editor
export const editorCreate: (config?: NativeEditorConfig) => number;
export const editorClose: (handle: number) => void;
export const editorLoad: (handle: number, draftJson: string) => string[];
export const editorUpdateParams: (handle: number, patchJson: string) => void;
export const editorRegisterEffectPackage: (handle: number, packageId: string, localPath: string) => void;
export const editorUnregisterEffectPackage: (handle: number, packageId: string) => void;
export const editorClone: (handle: number) => number;
export const editorIsLoaded: (handle: number) => boolean;
export const editorDurationMs: (handle: number) => number;
export const editorCanvasWidth: (handle: number) => number;
export const editorCanvasHeight: (handle: number) => number;
export const editorFpsNum: (handle: number) => number;
export const editorFpsDen: (handle: number) => number;
export const editorWarnings: (handle: number) => string[];
export const editorCurrentTarget: (handle: number) => number;
export const editorUsingGpuRenderer: (handle: number) => boolean;
export const editorUsingVulkanSurface: (handle: number) => boolean;
export const editorPresentedFrames: (handle: number) => number;
export const editorHitTest: (handle: number, ms: number, normX: number, normY: number) => NativeClipBounds | null;
export const editorQueryLayerBounds: (handle: number, ms: number) => NativeClipBounds[];
export const editorDumpPlan: (handle: number, ms?: number) => string;
export const editorAttachPlayer: (
  handle: number,
  isRetarget: boolean,
  surfaceId: string,
  width: number,
  height: number,
  config?: NativePlayerConfig
) => void;
export const editorAttachExporter: (
  handle: number,
  isRetarget: boolean,
  config: NativeExportConfig
) => void;
export const editorAttachGrabber: (
  handle: number,
  isRetarget: boolean,
  preferredImageEncoder?: string
) => void;
export const editorDetachTarget: (handle: number) => void;
export const editorReleaseResources: (handle: number) => void;
export const editorSuspend: (handle: number, level: number) => void;
export const editorResumePlayer: (
  handle: number,
  surfaceId: string,
  width: number,
  height: number,
  config?: NativePlayerConfig,
  resumePlayback?: boolean
) => void;
export const editorReplaceSurface: (
  handle: number,
  surfaceId: string | null,
  width?: number,
  height?: number
) => void;
export const editorResizeSurface: (handle: number, width: number, height: number) => void;
export const editorSetSurfaceFillMode: (handle: number, fillMode: number) => void;
export const editorSetBackgrounded: (handle: number, backgrounded: boolean) => void;
export const editorTrimMemory: (handle: number) => void;
export const editorSetRuntimeEventCallback: (
  handle: number,
  callback: ((event: NativeRuntimeEvent) => void) | null
) => void;
export const editorSetPerfMetricsEnabled: (handle: number, enabled: boolean) => void;
export const editorPollPerfMetrics: (handle: number) => NativePerfMetric[];

// Player
export const playerPrepare: (handle: number, ms?: number, waitReady?: boolean) => void;
export const playerPlay: (handle: number) => void;
export const playerPause: (handle: number) => void;
export const playerStop: (handle: number) => void;
export const playerSeek: (handle: number, ms: number) => void;
export const playerBeginScrub: (handle: number) => void;
export const playerScrub: (handle: number, ms: number, accuracy?: number) => void;
export const playerEndScrub: (handle: number, finalMs?: number) => void;
export const playerSetLooping: (handle: number, loop: boolean) => void;
export const playerSetVolume: (handle: number, volume: number) => void;
export const playerSetMuted: (handle: number, muted: boolean) => void;
export const playerSetProgressCallback: (
  handle: number,
  callback: ((snapshot: NativePlaybackSnapshot) => void) | null
) => void;
export const playerSnapshot: (handle: number) => NativePlaybackSnapshot;
export const playerIsLooping: (handle: number) => boolean;
export const playerDurationMs: (handle: number) => number;
export const playerIsActive: (handle: number) => boolean;
export const playerIsSilentAudioFallback: (handle: number) => boolean;

// Exporter
export const checkpointFromJson: (json: string) => NativeExportCheckpoint;
export const discardCheckpoint: (checkpointJson: string) => void;
export const exporterSetProgressCallback: (
  handle: number,
  callback: ((snapshot: NativeExportSnapshot) => void) | null
) => void;
export const exporterStart: (
  handle: number,
  callback?: ((snapshot: NativeExportSnapshot) => void) | null
) => void;
export const exporterPauseAndCheckpoint: (handle: number) => NativeExportCheckpoint;
export const exporterStartFromCheckpoint: (
  handle: number,
  checkpointJson: string,
  callback?: ((snapshot: NativeExportSnapshot) => void) | null
) => void;
export const exporterCancel: (handle: number) => void;
export const exporterWait: (handle: number) => void;
export const exporterSnapshot: (handle: number) => NativeExportSnapshot;
export const exporterIsActive: (handle: number) => boolean;
export const exporterIsRunning: (handle: number) => boolean;

// Grabber
export const grabberIsActive: (handle: number) => boolean;
export const grabberIsBatchRunning: (handle: number) => boolean;
export const grabberGrabBgra: (
  handle: number,
  ptsMs: number,
  options?: NativeGrabOptions
) => NativeRawBgraFrame;
export const grabberSaveFrame: (
  handle: number,
  ptsMs: number,
  outputPath: string,
  format?: number,
  quality?: number,
  options?: NativeGrabOptions
) => void;
export const grabberSaveContactSheet: (
  handle: number,
  outputPath: string,
  columns: number,
  rows: number,
  cellWidth: number,
  drawTimecode: boolean
) => void;
export const grabberCancelBatch: (handle: number) => void;
export const grabberWaitBatch: (handle: number) => void;

// MediaProbe & SDK
export const sdkVersion: () => string;
export const probeMedia: (path: string) => NativeMediaInfo;
export const listExportPresets: () => NativeExportPresetInfo[];

// Embedded CLI
export const cliCommandReferenceMarkdown: () => string;
export const cliCreateCancelSource: () => number;
export const cliCancelSource: (handle: number) => void;
export const cliReleaseCancelSource: (handle: number) => void;
export const cliSessionCreate: (config?: NativeCliSessionConfig) => number;
export const cliSessionClose: (handle: number) => void;
export const cliSessionDestroy: (handle: number) => void;
export const cliSessionCancelAll: (handle: number) => void;
export const cliSessionIsClosed: (handle: number) => boolean;
export const cliSessionActiveCount: (handle: number) => number;
export const cliSessionExecute: (
  sessionHandle: number,
  commandLine: string,
  cancelHandle?: number,
  onStdout?: ((chunk: string) => void) | null,
  onStderr?: ((chunk: string) => void) | null
) => NativeCliResult;
export const cliSessionExecuteAsync: (
  sessionHandle: number,
  commandLine: string,
  cancelHandle?: number,
  onStdout?: ((chunk: string) => void) | null,
  onStderr?: ((chunk: string) => void) | null
) => Promise<NativeCliResult>;
