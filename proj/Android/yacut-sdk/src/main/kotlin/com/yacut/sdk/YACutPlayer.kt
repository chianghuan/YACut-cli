// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

package com.yacut.sdk

/**
 * Control plane 1: real-time preview player (lifetime-bound to its owning [YACutEditor]).
 * Mirrors iOS `YACutPlayer` and C++ `yacut::editor::YACutPlayer`.
 */
class YACutPlayer internal constructor(private val editor: YACutEditor) {

    @Throws(YACutException::class)
    fun prepare(ms: Double = -1.0, waitReady: Boolean = false) {
        YACutNative.nativePlayerPrepare(editor.requireHandle(), ms, waitReady)
    }

    @Throws(YACutException::class)
    fun play() {
        YACutNative.nativePlayerPlay(editor.requireHandle())
    }

    @Throws(YACutException::class)
    fun pause() {
        YACutNative.nativePlayerPause(editor.requireHandle())
    }

    @Throws(YACutException::class)
    fun stop() {
        YACutNative.nativePlayerStop(editor.requireHandle())
    }

    @Throws(YACutException::class)
    fun seek(ms: Double) {
        YACutNative.nativePlayerSeek(editor.requireHandle(), ms)
    }

    @Throws(YACutException::class)
    fun beginScrub() {
        YACutNative.nativePlayerBeginScrub(editor.requireHandle())
    }

    @Throws(YACutException::class)
    fun scrub(ms: Double, accuracy: YACutScrubAccuracy = YACutScrubAccuracy.AUTO_VELOCITY) {
        YACutNative.nativePlayerScrub(editor.requireHandle(), ms, accuracy.nativeValue)
    }

    @Throws(YACutException::class)
    fun endScrub(ms: Double = 0.0, hasFinalPosition: Boolean = false) {
        YACutNative.nativePlayerEndScrub(editor.requireHandle(), ms, hasFinalPosition)
    }

    @Throws(YACutException::class)
    fun setLooping(loop: Boolean) {
        YACutNative.nativePlayerSetLooping(editor.requireHandle(), loop)
    }

    @Throws(YACutException::class)
    fun setVolume(volume: Float) {
        YACutNative.nativePlayerSetVolume(editor.requireHandle(), volume)
    }

    @Throws(YACutException::class)
    fun setMuted(muted: Boolean) {
        YACutNative.nativePlayerSetMuted(editor.requireHandle(), muted)
    }

    /** Registers or clears a playback progress listener (dispatched on the Main Looper). */
    fun setProgressListener(listener: ((YACutPlaybackSnapshot) -> Unit)?) {
        val h = editor.handle.get()
        if (h == 0L) return
        if (listener == null) {
            YACutNative.nativePlayerSetProgressCallback(h, null)
            return
        }
        val bridge = YACutNative.PlayerProgressBridge { snap ->
            editor.mainHandler.post { listener(snap) }
        }
        YACutNative.nativePlayerSetProgressCallback(h, bridge)
    }

    val snapshot: YACutPlaybackSnapshot
        get() {
            val h = editor.handle.get()
            return if (h != 0L) YACutNative.nativePlayerSnapshot(h) else YACutPlaybackSnapshot()
        }

    val isLooping: Boolean
        get() {
            val h = editor.handle.get()
            return h != 0L && YACutNative.nativePlayerIsLooping(h)
        }

    val durationMs: Double
        get() {
            val h = editor.handle.get()
            return if (h != 0L) YACutNative.nativePlayerDurationMs(h) else 0.0
        }

    val isActive: Boolean
        get() {
            val h = editor.handle.get()
            return h != 0L && YACutNative.nativePlayerIsActive(h)
        }

    val isSilentAudioFallback: Boolean
        get() {
            val h = editor.handle.get()
            return h != 0L && YACutNative.nativePlayerIsSilentAudioFallback(h)
        }
}
