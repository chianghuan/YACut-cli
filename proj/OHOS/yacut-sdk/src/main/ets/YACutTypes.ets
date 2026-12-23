// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

/**
 * Unified SDK error codes (1:1 parity with Android `YACutErrorCode` & iOS `YACutErrorCode`).
 */
export enum YACutErrorCode {
  OK = 0,
  INVALID_ARGUMENT = 1,
  NOT_FOUND = 2,
  NOT_READY = 3,
  CANCELLED = 4,
  PARSE_ERROR = 5,
  CONTAINER_OPEN_FAILED = 6,
  DECODE_FAILED = 7,
  RENDER_FAILED = 8,
  ENCODE_FAILED = 9,
  MUX_FAILED = 10,
  AUDIO_FAILED = 11,
  IO_FAILED = 12,
  UNSUPPORTED = 13,
  INTERNAL = 14,
  SESSION_INVALIDATED = 15,
  SURFACE_LOST = 16,
  DEVICE_LOST = 17
}

export class YACutError extends Error {
  readonly code: YACutErrorCode;
  readonly rawErrorCode: number;

  constructor(code: YACutErrorCode, message: string, rawErrorCode: number = 0) {
    super(message);
    this.name = 'YACutError';
    this.code = code;
    this.rawErrorCode = rawErrorCode;
  }
}

export enum YACutFillMode {
  ASPECT_FIT = 0,
  ASPECT_FILL = 1,
  STRETCH = 2
}

export enum YACutWorkingPrecision {
  AUTO_DETECT = 0,
  BIT8 = 1,
  FLOAT16 = 2
}

export enum YACutWorkingColorSpace {
  BT709_SDR = 0,
  DISPLAY_P3 = 1,
  BT2020_HDR = 2,
  ACES_CG = 3
}

export enum YACutEditorTarget {
  NONE = 0,
  PLAYER = 1,
  EXPORTER = 2,
  GRABBER = 3
}

export enum YACutPlayerState {
  STOPPED = 0,
  PLAYING = 1,
  PAUSED = 2,
  SCRUBBING = 3,
  END_OF_STREAM = 4,
  ERROR = 5
}

export enum YACutScrubAccuracy {
  AUTO_VELOCITY = 0,
  FAST_KEYFRAME = 1,
  EXACT = 2
}

export enum YACutExportState {
  IDLE = 0,
  RUNNING = 1,
  COMPLETED = 2,
  CANCELLED = 3,
  FAILED = 4,
  PAUSED = 5
}

export enum YACutGrabFormat {
  PNG = 0,
  JPEG = 1,
  BMP = 2,
  WEBP = 3
}

export enum YACutMediaKind {
  UNKNOWN = 0,
  VIDEO = 1,
  AUDIO = 2,
  IMAGE = 3
}

export enum YACutSuspendLevel {
  LIGHT = 0,
  DEEP = 1
}

export enum YACutRuntimeEventKind {
  SURFACE_LOST = 0,
  DEVICE_LOST = 1,
  AUDIO_FALLBACK_SILENT = 2,
  AUDIO_RECOVERED = 3,
  EXPORT_SUSPENDED = 4
}

export interface YACutEditorConfig {
  resourceRoot?: string;
  fpsNum?: number;
  fpsDen?: number;
  preferGpu?: boolean;
  workingPrecision?: YACutWorkingPrecision;
  workingColorSpace?: YACutWorkingColorSpace;
  decodeSessionSoftLimit?: number;
  enableMetrics?: boolean;
}

export interface YACutPlayerConfig {
  fpsNum?: number;
  fpsDen?: number;
  loop?: boolean;
  initialVolume?: number;
  initialMuted?: boolean;
  fillMode?: YACutFillMode;
  previewScale?: number;
  enableAudio?: boolean;
  allowSilentAudioFallback?: boolean;
}

export interface YACutExportConfig {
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

export interface YACutGrabOptions {
  width?: number;
  height?: number;
  fillMode?: YACutFillMode;
  alignEven?: boolean;
  keyframeOnly?: boolean;
}

export interface YACutRawBgraFrame {
  width: number;
  height: number;
  stride: number;
  ptsMs: number;
  actualPtsMs: number;
  pixels: ArrayBuffer;
}

export interface YACutClipBounds {
  trackId: string;
  clipId: string;
  layer: number;
  normX: number;
  normY: number;
  normWidth: number;
  normHeight: number;
}

export interface YACutPerfMetric {
  name: string;
  p50Ms: number;
  p95Ms: number;
  sampleCount: number;
  hasPresent: boolean;
  presentP50Ms: number;
  presentP95Ms: number;
}

export interface YACutRuntimeEvent {
  kind: YACutRuntimeEventKind;
  errorCode: YACutErrorCode;
  message: string;
}

export interface YACutPlaybackSnapshot {
  state: YACutPlayerState;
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
  lastError: YACutErrorCode;
}

export interface YACutExportSnapshot {
  state: YACutExportState;
  progress: number;
  exportedPtsMs: number;
  exportDurationMs: number;
  draftDurationMs: number;
  committedFrames: number;
  totalFrames: number;
  bytesWritten: number;
  activeVideoBackend: string;
  activeAudioBackend: string;
  errorCode: YACutErrorCode;
  errorMessage?: string;
}

export interface YACutExportCheckpoint {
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

export interface YACutMediaInfo {
  kind: YACutMediaKind;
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

export interface YACutExportPresetInfo {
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
