package sh.pascal.vinylbridge

import android.os.Handler
import android.os.Looper
import java.io.BufferedInputStream
import java.io.File
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import kotlin.math.log10
import kotlin.math.sqrt

/**
 * Records the bridge's live line-in (pulled as a 24-bit WAV stream from the
 * capture-tap server) and auto-splits it into one WAV per track.
 *
 * A level detector on the PCM drives a small state machine: while LISTENING we
 * watch for the signal to rise above [START_DB]; once it holds we open a new
 * file (back-filling a short pre-roll so the attack isn't clipped) and switch
 * to RECORDING; when the level stays below [STOP_DB] for [STOP_HOLD_MS] (an
 * inter-track gap or end of side) we trim the trailing silence, close the file,
 * and go back to LISTENING. Arm once, get a file per track.
 *
 * Singleton so a recording survives Activity recreation; the UI polls [snapshot]
 * and is told about finished files via [onTrackFinalized].
 */
object CaptureRecorder {

    const val CAPTURE_PORT = 8088

    // Detection tuning (dBFS over 24-bit). Vinyl surface noise sits around
    // -55..-65 dBFS; music is well above -40.
    private const val START_DB = -45.0
    private const val START_HOLD_MS = 300.0
    private const val STOP_DB = -55.0
    private const val STOP_HOLD_MS = 2500.0   // gap that ends a track
    private const val PREROLL_MS = 400.0
    private const val TAIL_MS = 300.0          // audio kept after last loud block
    private const val MIN_TRACK_SEC = 2.0      // shorter segments are discarded

    private const val SAMPLE_RATE = 48_000
    private const val CHANNELS = 2
    private const val BYTES_PER_SAMPLE = 3
    private const val FRAME_BYTES = CHANNELS * BYTES_PER_SAMPLE
    private const val BYTE_RATE = SAMPLE_RATE * FRAME_BYTES

    data class State(
        val armed: Boolean,
        val recording: Boolean,
        val levelDb: Double,
        val trackCount: Int,
        val currentTrackSec: Double,
        val error: String?,
    )

    /** Called on the main thread whenever a track file is completed/kept. */
    var onTrackFinalized: ((File) -> Unit)? = null

    private val main = Handler(Looper.getMainLooper())

    @Volatile private var armed = false
    @Volatile private var recording = false
    @Volatile private var levelDb = -120.0
    @Volatile private var trackCount = 0
    @Volatile private var currentSec = 0.0
    @Volatile private var error: String? = null

    private var thread: Thread? = null
    private var conn: HttpURLConnection? = null

    val isActive get() = armed

    fun snapshot() = State(armed, recording, levelDb, trackCount, currentSec, error)

    /** Build the capture-stream URL from a discovered control base URL. */
    fun captureUrl(baseUrl: String): String {
        val u = URL(baseUrl)
        return "http://${u.host}:$CAPTURE_PORT/capture.wav"
    }

    fun arm(baseUrl: String, dir: File) {
        if (armed) return
        error = null
        trackCount = 0
        armed = true
        recording = false
        val url = captureUrl(baseUrl)
        thread = Thread({ run(url, dir) }, "vinyl-recorder").also { it.start() }
    }

    fun stop() {
        armed = false
        runCatching { conn?.disconnect() } // unblocks the read in run()
        thread?.let { runCatching { it.join(800) } }
        thread = null
    }

    private fun run(url: String, dir: File) {
        var wav: WavFile? = null
        try {
            val c = (URL(url).openConnection() as HttpURLConnection).apply {
                connectTimeout = 5000
                readTimeout = 15000
                requestMethod = "GET"
            }
            conn = c
            if (c.responseCode != 200) {
                error = "capture stream HTTP ${c.responseCode}"
                armed = false
                return
            }
            val input = BufferedInputStream(c.inputStream)
            skipWavHeader(input)

            // Rolling pre-roll of the most recent audio while LISTENING.
            val preroll = ArrayDeque<ByteArray>()
            var prerollBytes = 0
            val prerollCap = (PREROLL_MS / 1000.0 * BYTE_RATE).toInt()

            var loudMs = 0.0
            var quietMs = 0.0

            val buf = ByteArray(8 * 1024)
            var carry = ByteArray(0)

            while (armed) {
                val n = input.read(buf)
                if (n < 0) break

                // Keep processing frame-aligned; stash any 1..5 leftover bytes.
                val total = carry.size + n
                val usable = total - (total % FRAME_BYTES)
                if (usable <= 0) {
                    carry = concat(carry, buf, n)
                    continue
                }
                val block = ByteArray(usable)
                val fromCarry = minOf(carry.size, usable)
                System.arraycopy(carry, 0, block, 0, fromCarry)
                System.arraycopy(buf, 0, block, fromCarry, usable - fromCarry)
                carry = if (total > usable) {
                    // remaining bytes all came from buf
                    buf.copyOfRange(n - (total - usable), n)
                } else ByteArray(0)

                val db = blockDb(block, usable)
                levelDb = db
                val blockMs = (usable / FRAME_BYTES) * 1000.0 / SAMPLE_RATE

                if (!recording) {
                    preroll.addLast(block); prerollBytes += usable
                    while (prerollBytes > prerollCap && preroll.size > 1) {
                        prerollBytes -= preroll.removeFirst().size
                    }
                    if (db > START_DB) {
                        loudMs += blockMs
                        if (loudMs >= START_HOLD_MS) {
                            wav = openTrack(dir, preroll)
                            preroll.clear(); prerollBytes = 0
                            recording = true
                            quietMs = 0.0
                            currentSec = wav.durationSec()
                        }
                    } else {
                        loudMs = 0.0
                    }
                } else {
                    val w = wav!!
                    w.write(block, usable)
                    currentSec = w.durationSec()
                    if (db > STOP_DB) {
                        quietMs = 0.0
                        w.markLoud()
                    } else {
                        quietMs += blockMs
                        if (quietMs >= STOP_HOLD_MS) {
                            closeTrack(w)
                            wav = null
                            recording = false
                            loudMs = 0.0
                            currentSec = 0.0
                        }
                    }
                }
            }
        } catch (e: Exception) {
            if (armed) error = e.message ?: e.javaClass.simpleName
        } finally {
            wav?.let { closeTrack(it) }
            recording = false
            armed = false
            runCatching { conn?.disconnect() }
            conn = null
        }
    }

    private fun openTrack(dir: File, preroll: Collection<ByteArray>): WavFile {
        val name = "vinyl-" + STAMP.format(Date()) + ".wav"
        val wav = WavFile(File(dir, name))
        for (chunk in preroll) wav.write(chunk, chunk.size)
        wav.markLoud()
        trackCount += 1
        return wav
    }

    private fun closeTrack(wav: WavFile) {
        if (wav.durationSec() < MIN_TRACK_SEC) {
            wav.discard()
            trackCount = (trackCount - 1).coerceAtLeast(0)
            return
        }
        wav.finalize(trimToLoud = true, tailBytes = (TAIL_MS / 1000.0 * BYTE_RATE).toLong())
        val f = wav.file
        main.post { onTrackFinalized?.invoke(f) }
    }

    /** Read past the 44-byte canonical WAV header the tap server sends. */
    private fun skipWavHeader(s: InputStream) {
        val h = ByteArray(WavFile.HEADER_BYTES)
        var off = 0
        while (off < h.size) {
            val n = s.read(h, off, h.size - off)
            if (n < 0) break
            off += n
        }
    }

    private fun concat(a: ByteArray, b: ByteArray, bLen: Int): ByteArray {
        val out = ByteArray(a.size + bLen)
        System.arraycopy(a, 0, out, 0, a.size)
        System.arraycopy(b, 0, out, a.size, bLen)
        return out
    }

    private fun blockDb(buf: ByteArray, len: Int): Double {
        var acc = 0.0
        var count = 0
        var i = 0
        while (i + 2 < len) {
            val b0 = buf[i].toInt() and 0xFF
            val b1 = buf[i + 1].toInt() and 0xFF
            val b2 = buf[i + 2].toInt() // signed: sign-extends the 24-bit sample
            val s = (b2 shl 16) or (b1 shl 8) or b0
            acc += s.toDouble() * s
            count++
            i += 3
        }
        if (count == 0) return -120.0
        val rms = sqrt(acc / count)
        if (rms < 1.0) return -120.0
        return 20.0 * log10(rms / 8_388_608.0)
    }

    private val STAMP = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US)
}
