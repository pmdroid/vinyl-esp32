package sh.pascal.vinylbridge

import android.content.Context
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.net.Uri
import android.os.Handler
import android.os.Looper
import java.io.BufferedInputStream
import java.io.DataInputStream
import java.io.File
import java.io.InputStream

/**
 * Plays a PCM WAV file via [AudioTrack] in float mode. We decode 16/24/32-bit
 * PCM to float ourselves because Android's [android.media.MediaPlayer] does not
 * reliably play 24-bit WAV — which is exactly what the bridge records.
 *
 * Source can be an in-app [File] or a content [Uri] from the system picker.
 * One player instance, one track at a time. Callbacks fire on the main thread.
 */
class WavPlayer(private val context: Context) {

    /** (positionSec, durationSec, isPlaying) — fired ~5x/sec while loaded. */
    var onProgress: ((Double, Double, Boolean) -> Unit)? = null
    var onCompletion: (() -> Unit)? = null

    private val main = Handler(Looper.getMainLooper())

    private data class Fmt(
        val sampleRate: Int,
        val channels: Int,
        val bits: Int,
        val dataOffset: Long,
        val dataLen: Long,
    )

    private var openSource: (() -> InputStream)? = null
    private var fmt: Fmt? = null

    private var thread: Thread? = null
    @Volatile private var paused = false
    @Volatile private var stopRequested = false
    @Volatile private var seekToFrame = -1L
    @Volatile private var posFrame = 0L

    val isLoaded get() = fmt != null
    val durationSec: Double
        get() = fmt?.let { it.dataLen.toDouble() / (it.sampleRate.toLong() * it.channels * (it.bits / 8)) } ?: 0.0

    fun play(file: File) = start { file.inputStream() }

    fun play(uri: Uri) = start {
        context.contentResolver.openInputStream(uri)
            ?: throw IllegalStateException("cannot open $uri")
    }

    private fun start(source: () -> InputStream) {
        stop()
        openSource = source
        fmt = source().use { parseHeader(it) }
        posFrame = 0
        seekToFrame = 0
        paused = false
        stopRequested = false
        thread = Thread({ runLoop() }, "wav-player").also { it.start() }
    }

    fun pauseToggle() {
        if (fmt == null) return
        paused = !paused
    }

    fun seekTo(sec: Double) {
        val f = fmt ?: return
        seekToFrame = (sec * f.sampleRate).toLong().coerceIn(0, framesTotal(f))
    }

    fun stop() {
        stopRequested = true
        thread?.let { runCatching { it.join(500) } }
        thread = null
    }

    fun release() {
        stop()
        fmt = null
        openSource = null
    }

    private fun framesTotal(f: Fmt) = f.dataLen / (f.channels * (f.bits / 8))

    private fun runLoop() {
        val f = fmt ?: return
        val source = openSource ?: return
        val frameBytes = f.channels * (f.bits / 8)
        val totalFrames = framesTotal(f)

        val channelMask =
            if (f.channels == 1) AudioFormat.CHANNEL_OUT_MONO else AudioFormat.CHANNEL_OUT_STEREO
        val minBuf = AudioTrack.getMinBufferSize(
            f.sampleRate, channelMask, AudioFormat.ENCODING_PCM_FLOAT
        ).coerceAtLeast(f.sampleRate * f.channels * 4 / 4) // ~0.25s floor

        val track = AudioTrack.Builder()
            .setAudioAttributes(
                AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                    .build()
            )
            .setAudioFormat(
                AudioFormat.Builder()
                    .setEncoding(AudioFormat.ENCODING_PCM_FLOAT)
                    .setSampleRate(f.sampleRate)
                    .setChannelMask(channelMask)
                    .build()
            )
            .setTransferMode(AudioTrack.MODE_STREAM)
            .setBufferSizeInBytes(minBuf)
            .build()
        track.play()

        val chunkFrames = 2048
        val raw = ByteArray(chunkFrames * frameBytes)
        val floats = FloatArray(chunkFrames * f.channels)
        val scale = when (f.bits) {
            16 -> 1f / 32768f
            24 -> 1f / 8388608f
            else -> 1f / 2147483648f
        }

        var stream: InputStream? = null
        var lastTick = 0L
        try {
            while (!stopRequested) {
                if (seekToFrame >= 0) {
                    posFrame = seekToFrame
                    seekToFrame = -1
                    stream?.close()
                    stream = openAt(source, f.dataOffset + posFrame * frameBytes)
                    track.pause(); track.flush(); track.play()
                }
                if (paused) {
                    emitProgress(false)
                    Thread.sleep(60)
                    continue
                }
                val s = stream ?: openAt(source, f.dataOffset + posFrame * frameBytes).also { stream = it }

                val framesLeft = totalFrames - posFrame
                if (framesLeft <= 0) break
                val want = (minOf(framesLeft, chunkFrames.toLong()).toInt()) * frameBytes
                val got = readFully(s, raw, want)
                if (got <= 0) break
                val frames = got / frameBytes

                decode(raw, frames * f.channels, f.bits, scale, floats)
                track.write(floats, 0, frames * f.channels, AudioTrack.WRITE_BLOCKING)
                posFrame += frames

                val now = System.currentTimeMillis()
                if (now - lastTick >= 200) { emitProgress(true); lastTick = now }
            }
            if (!stopRequested) {
                track.stop()
                emitProgress(false)
                main.post { onCompletion?.invoke() }
            }
        } catch (_: InterruptedException) {
        } catch (_: Exception) {
        } finally {
            runCatching { stream?.close() }
            runCatching { track.release() }
        }
    }

    private fun emitProgress(playing: Boolean) {
        val f = fmt ?: return
        val pos = posFrame.toDouble() / f.sampleRate
        main.post { onProgress?.invoke(pos, durationSec, playing) }
    }

    private fun decode(raw: ByteArray, samples: Int, bits: Int, scale: Float, out: FloatArray) {
        when (bits) {
            16 -> for (i in 0 until samples) {
                val b0 = raw[i * 2].toInt() and 0xFF
                val b1 = raw[i * 2 + 1].toInt()
                out[i] = ((b1 shl 8) or b0) * scale
            }
            24 -> for (i in 0 until samples) {
                val b0 = raw[i * 3].toInt() and 0xFF
                val b1 = raw[i * 3 + 1].toInt() and 0xFF
                val b2 = raw[i * 3 + 2].toInt() // signed -> sign-extends top byte
                out[i] = ((b2 shl 16) or (b1 shl 8) or b0) * scale
            }
            else -> for (i in 0 until samples) {
                val b0 = raw[i * 4].toInt() and 0xFF
                val b1 = raw[i * 4 + 1].toInt() and 0xFF
                val b2 = raw[i * 4 + 2].toInt() and 0xFF
                val b3 = raw[i * 4 + 3].toInt()
                out[i] = ((b3 shl 24) or (b2 shl 16) or (b1 shl 8) or b0) * scale
            }
        }
    }

    private fun openAt(source: () -> InputStream, byteOffset: Long): InputStream {
        val s = BufferedInputStream(source())
        var skip = byteOffset
        while (skip > 0) {
            val n = s.skip(skip)
            if (n <= 0) break
            skip -= n
        }
        return s
    }

    private fun readFully(s: InputStream, buf: ByteArray, want: Int): Int {
        var off = 0
        while (off < want) {
            val n = s.read(buf, off, want - off)
            if (n < 0) break
            off += n
        }
        return off
    }

    /** Parse RIFF/WAVE chunks for the fmt and data descriptors. */
    private fun parseHeader(input: InputStream): Fmt {
        val s = DataInputStream(BufferedInputStream(input))
        require(read4(s) == "RIFF") { "not a RIFF file" }
        s.skipBytes(4) // riff size
        require(read4(s) == "WAVE") { "not a WAVE file" }

        var rate = 48_000; var ch = 2; var bits = 24
        var offset = 12L // consumed RIFF(4)+size(4)+WAVE(4)
        while (true) {
            val id = read4(s); offset += 4
            val size = readIntLE(s); offset += 4
            when (id) {
                "fmt " -> {
                    readShortLE(s)                 // audio format
                    ch = readShortLE(s)
                    rate = readIntLE(s)
                    readIntLE(s)                   // byte rate
                    readShortLE(s)                 // block align
                    bits = readShortLE(s)
                    val consumed = 16
                    if (size > consumed) s.skipBytes(size - consumed)
                    offset += size.toLong()
                }
                "data" -> return Fmt(rate, ch, bits, offset, size.toLong() and 0xFFFFFFFFL)
                else -> { s.skipBytes(size); offset += size.toLong() }
            }
        }
    }

    private fun read4(s: DataInputStream): String {
        val b = ByteArray(4); s.readFully(b); return String(b, Charsets.US_ASCII)
    }
    private fun readIntLE(s: DataInputStream): Int {
        val b = ByteArray(4); s.readFully(b)
        return (b[0].toInt() and 0xFF) or ((b[1].toInt() and 0xFF) shl 8) or
            ((b[2].toInt() and 0xFF) shl 16) or ((b[3].toInt() and 0xFF) shl 24)
    }
    private fun readShortLE(s: DataInputStream): Int {
        val b = ByteArray(2); s.readFully(b)
        return (b[0].toInt() and 0xFF) or ((b[1].toInt() and 0xFF) shl 8)
    }
}
