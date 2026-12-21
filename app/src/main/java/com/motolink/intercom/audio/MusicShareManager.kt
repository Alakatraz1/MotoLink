package com.motolink.intercom.audio

import android.annotation.SuppressLint
import android.content.Context
import android.content.Intent
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.util.Log
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Captures internal device media playback (Spotify, YouTube Music, local players) on the Host
 * using Android's AudioPlaybackCapture API (API 29+) and streams 16 kHz mono PCM frames to the
 * native C++20 engine for Opus encoding, XChaCha20-Poly1305 encryption, and multi-hop mesh relay.
 *
 * Strictly excludes USAGE_VOICE_COMMUNICATION so intercom voice never loops back into music.
 */
class MusicShareManager(
    context: Context,
    private val onStoppedUnexpectedly: () -> Unit
) {
    private val appContext = context.applicationContext
    private val projectionManager =
        appContext.getSystemService(Context.MEDIA_PROJECTION_SERVICE) as? MediaProjectionManager
    private val mainHandler = Handler(Looper.getMainLooper())

    private val running = AtomicBoolean(false)
    private var mediaProjection: MediaProjection? = null
    private var audioRecord: AudioRecord? = null
    private var captureThread: Thread? = null

    private val projectionCallback = object : MediaProjection.Callback() {
        override fun onStop() {
            if (running.get()) {
                Log.i(TAG, "MediaProjection stopped by system")
                stop()
                mainHandler.post { onStoppedUnexpectedly() }
            }
        }
    }

    val isSharing: Boolean
        get() = running.get()

    @SuppressLint("MissingPermission")
    fun start(resultCode: Int, data: Intent): Boolean {
        stop()
        val mgr = projectionManager ?: run {
            Log.w(TAG, "MediaProjectionManager unavailable")
            return false
        }

        val projection = try {
            mgr.getMediaProjection(resultCode, data)
        } catch (t: Throwable) {
            Log.w(TAG, "getMediaProjection failed", t)
            return false
        } ?: return false

        return try {
            // Android 14/15 requirement: register callback BEFORE starting capture.
            projection.registerCallback(projectionCallback, mainHandler)

            val config = AudioPlaybackCaptureConfiguration.Builder(projection)
                .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
                .addMatchingUsage(AudioAttributes.USAGE_GAME)
                .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
                .excludeUsage(AudioAttributes.USAGE_VOICE_COMMUNICATION)
                .build()

            val format = AudioFormat.Builder()
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setSampleRate(SAMPLE_RATE)
                .setChannelMask(AudioFormat.CHANNEL_IN_MONO)
                .build()

            val minBuf = AudioRecord.getMinBufferSize(
                SAMPLE_RATE,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT
            ).coerceAtLeast(FRAME_SAMPLES * 2)
            val bufferBytes = maxOf(minBuf, FRAME_SAMPLES * 2 * 4)

            val record = AudioRecord.Builder()
                .setAudioFormat(format)
                .setBufferSizeInBytes(bufferBytes)
                .setAudioPlaybackCaptureConfig(config)
                .build()

            if (record.state != AudioRecord.STATE_INITIALIZED) {
                record.release()
                projection.unregisterCallback(projectionCallback)
                projection.stop()
                Log.w(TAG, "AudioRecord failed to initialize for music capture")
                return false
            }

            mediaProjection = projection
            audioRecord = record
            running.set(true)
            NativeAudioBridge.setMusicShareActive(true)
            record.startRecording()

            captureThread = Thread({
                Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO)
                val buf = ShortArray(FRAME_SAMPLES)
                while (running.get()) {
                    val read = try {
                        record.read(buf, 0, buf.size, AudioRecord.READ_BLOCKING)
                    } catch (_: Throwable) {
                        break
                    }
                    if (read > 0 && running.get()) {
                        NativeAudioBridge.pushMusicPcm(buf, read)
                    } else if (read < 0) {
                        Log.w(TAG, "Music AudioRecord.read returned $read")
                        break
                    }
                }
            }, "MotoLinkMusicCapture").apply {
                isDaemon = true
                start()
            }

            Log.i(TAG, "Host music capture started (16 kHz mono, 60 ms frames)")
            true
        } catch (t: Throwable) {
            Log.w(TAG, "Failed to start AudioPlaybackCapture", t)
            runCatching { projection.unregisterCallback(projectionCallback) }
            runCatching { projection.stop() }
            stop()
            false
        }
    }

    fun stop() {
        val wasRunning = running.getAndSet(false)
        NativeAudioBridge.setMusicShareActive(false)

        val record = audioRecord
        audioRecord = null
        if (record != null) {
            runCatching { record.stop() }
        }

        val thread = captureThread
        captureThread = null
        if (thread != null && thread !== Thread.currentThread()) {
            runCatching { thread.join(350L) }
        }

        if (record != null) {
            runCatching { record.release() }
        }

        val projection = mediaProjection
        mediaProjection = null
        if (projection != null) {
            runCatching { projection.unregisterCallback(projectionCallback) }
            runCatching { projection.stop() }
        }

        if (wasRunning) {
            Log.i(TAG, "Host music capture stopped")
        }
    }

    companion object {
        private const val TAG = "MotoLinkMusic"
        private const val SAMPLE_RATE = 16000
        private const val FRAME_SAMPLES = 960  // 60 ms @ 16 kHz
    }
}
