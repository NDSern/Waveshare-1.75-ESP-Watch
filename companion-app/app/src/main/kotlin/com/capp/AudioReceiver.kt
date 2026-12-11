/*
 * SPDX-FileCopyrightText: 2026 Waveshare
 *
 * SPDX-License-Identifier: Apache-2.0
 */

package com.capp

import android.util.Log
import com.capp.protocol.WatchProtocol
import java.io.File
import java.io.RandomAccessFile

/**
 * Reassembles the WAV the watch sends over AUDIO_UPLOAD (0xFE12).
 *
 * The first frame carries `"WAU1"` plus the total byte count in little-endian,
 * every later frame is raw PCM. The file is only reported as complete when the
 * received count matches the announced one exactly: a transfer interrupted by a
 * disconnect would otherwise leave a truncated WAV that MediaPlayer plays as
 * noise or silence.
 *
 * Writes straight to a file rather than growing a ByteArray, because a transfer
 * can be several megabytes and the phone is also running a foreground service.
 */
class AudioReceiver(private val cacheDir: File) {

    /** Result of the most recently completed transfer. */
    data class Completed(val file: File, val bytes: Int)

    private var file: RandomAccessFile? = null
    private var path: File? = null
    private var expected = -1
    private var received = 0
    private var haveHeader = false

    /** True while a transfer has been started and not yet completed. */
    val inProgress: Boolean get() = haveHeader

    /**
     * Feeds one AUDIO_UPLOAD frame.
     *
     * @return the finished file when this frame completed a valid transfer,
     *         otherwise null.
     */
    fun onFrame(value: ByteArray): Completed? {
        /* The magic can arrive at any time: a retried upload or a transfer the
         * phone dropped mid-way restarts cleanly instead of corrupting the file
         * already being written. */
        val hasMagic = value.size >= WatchProtocol.AUDIO_HEADER_LEN &&
            value.copyOfRange(0, 4).contentEquals(WatchProtocol.AUDIO_MAGIC)
        if (hasMagic) {
            reset()
            expected = le32(value, 4)
            if (expected <= 0 || expected > WatchProtocol.AUDIO_MAX_BYTES) {
                Log.w(TAG, "audio: implausible length $expected")
                reset()
                return null
            }
            val target = File(cacheDir, "watch-recording.wav")
            try {
                file = RandomAccessFile(target, "rw").apply { setLength(0) }
            } catch (e: Exception) {
                Log.e(TAG, "audio: cannot open cache file", e)
                reset()
                return null
            }
            path = target
            received = 0
            haveHeader = true
            /* The watch sends PCM only; the container is built here. Writing the
             * header first also means the file is a valid WAV for its whole
             * life, so a transfer cut short leaves something diagnosable. */
            try {
                file?.write(wavHeader(expected))
            } catch (e: Exception) {
                Log.e(TAG, "audio: cannot write header", e)
                reset()
                return null
            }
            val payload = value.size - WatchProtocol.AUDIO_HEADER_LEN
            if (payload > 0) write(value, WatchProtocol.AUDIO_HEADER_LEN, payload)
        } else if (haveHeader) {
            write(value, 0, value.size)
        } else {
            /* A frame before the header: nothing to attach it to. */
            return null
        }

        if (expected < 0 || received < expected) return null
        if (received != expected) {
            Log.w(TAG, "audio: length mismatch (${received} of $expected)")
            reset()
            return null
        }

        val done = path
        closeFile()
        haveHeader = false
        expected = -1
        received = 0
        /* A WAV shorter than its own header cannot be played; treat it as a
         * failed transfer rather than handing MediaPlayer something broken. */
        if (done == null || !done.exists() || done.length() < 44) {
            return null
        }
        Log.i(TAG, "audio: received ${done.length()} bytes")
        return Completed(done, done.length().toInt())
    }

    /** Drops a partial transfer, e.g. after a disconnect. */
    fun reset() {
        closeFile()
        haveHeader = false
        expected = -1
        received = 0
    }

    private fun write(src: ByteArray, offset: Int, length: Int) {
        val f = file ?: return
        try {
            f.write(src, offset, length)
            received += length
        } catch (e: Exception) {
            Log.e(TAG, "audio: write failed", e)
            reset()
        }
    }

    private fun closeFile() {
        try {
            file?.close()
        } catch (_: Exception) {
        }
        file = null
    }

    private fun le32(b: ByteArray, at: Int): Int =
        (b[at].toInt() and 0xFF) or
            ((b[at + 1].toInt() and 0xFF) shl 8) or
            ((b[at + 2].toInt() and 0xFF) shl 16) or
            ((b[at + 3].toInt() and 0xFF) shl 24)

    /**
     * A 44-byte PCM WAV header for [pcmBytes] of mono 16-bit audio at the rate
     * the watch converts to. The watch deliberately sends no header so the
     * transfer carries the minimum number of bytes; MediaPlayer needs one, and
     * it is cheaper to build it here than to send 44 bytes over the air.
     */
    private fun wavHeader(pcmBytes: Int): ByteArray {
        val out = java.nio.ByteBuffer.allocate(44).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        out.put("RIFF".toByteArray())
        out.putInt(pcmBytes + 36)
        out.put("WAVE".toByteArray())
        out.put("fmt ".toByteArray())
        out.putInt(16)                                  // PCM fmt chunk size
        out.putShort(1)                                 // uncompressed PCM
        out.putShort(1)                                 // mono
        out.putInt(WatchProtocol.AUDIO_SAMPLE_RATE)
        out.putInt(WatchProtocol.AUDIO_SAMPLE_RATE * 2) // byte rate
        out.putShort(2)                                 // block align
        out.putShort(16)                                // bits per sample
        out.put("data".toByteArray())
        out.putInt(pcmBytes)
        return out.array()
    }

    private companion object {
        const val TAG = "CAppAudio"
    }
}
