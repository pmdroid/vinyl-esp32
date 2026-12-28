package sh.pascal.vinylbridge

import java.io.File
import java.io.RandomAccessFile

/**
 * Streaming writer for a canonical 24-bit PCM WAV file. The 44-byte header is
 * written up front with placeholder sizes; [finalize] truncates any trailing
 * silence and patches the RIFF/data sizes, so the file is valid even though we
 * don't know the length when we start.
 */
class WavFile(
    val file: File,
    private val sampleRate: Int = 48_000,
    private val channels: Int = 2,
    private val bitsPerSample: Int = 24,
) {
    private val raf = RandomAccessFile(file, "rw")
    private val blockAlign = channels * (bitsPerSample / 8)

    /** File offset of the audio after the most recent above-threshold block,
     * so [finalize] can drop a trailing silent tail. -1 until first write. */
    var lastLoudOffset: Long = HEADER_BYTES.toLong()
        private set

    init {
        raf.setLength(0)
        raf.write(ByteArray(HEADER_BYTES)) // placeholder, patched in finalize
    }

    /** Append [len] bytes of interleaved little-endian PCM. */
    fun write(data: ByteArray, len: Int) {
        raf.write(data, 0, len)
    }

    /** Mark the current end of file as the last point with real audio. */
    fun markLoud() {
        lastLoudOffset = raf.filePointer
    }

    /** PCM bytes written so far (excludes the header). */
    fun dataBytes(): Long = raf.filePointer - HEADER_BYTES

    fun durationSec(): Double =
        dataBytes().toDouble() / (sampleRate.toLong() * blockAlign)

    /**
     * Patch the header and close. If [trimToLoud] is set, the file is first
     * truncated to [lastLoudOffset] plus [tailBytes] of cushion, dropping the
     * trailing silence that accumulated while we waited out the gap.
     */
    fun finalize(trimToLoud: Boolean = true, tailBytes: Long = 0) {
        if (trimToLoud) {
            val keep = (lastLoudOffset + tailBytes)
                .coerceIn(HEADER_BYTES.toLong(), raf.length())
            // Keep on a frame boundary.
            val aligned = HEADER_BYTES + ((keep - HEADER_BYTES) / blockAlign) * blockAlign
            raf.setLength(aligned)
        }
        val dataLen = (raf.length() - HEADER_BYTES).toInt()
        val byteRate = sampleRate * blockAlign

        raf.seek(0)
        raf.writeBytes("RIFF")
        writeIntLE(36 + dataLen)
        raf.writeBytes("WAVE")
        raf.writeBytes("fmt ")
        writeIntLE(16)
        writeShortLE(1)               // PCM
        writeShortLE(channels)
        writeIntLE(sampleRate)
        writeIntLE(byteRate)
        writeShortLE(blockAlign)
        writeShortLE(bitsPerSample)
        raf.writeBytes("data")
        writeIntLE(dataLen)
        raf.close()
    }

    /** Discard the file entirely (e.g. a segment too short to keep). */
    fun discard() {
        runCatching { raf.close() }
        file.delete()
    }

    private fun writeIntLE(v: Int) {
        raf.write(byteArrayOf(
            (v and 0xFF).toByte(),
            ((v shr 8) and 0xFF).toByte(),
            ((v shr 16) and 0xFF).toByte(),
            ((v shr 24) and 0xFF).toByte(),
        ))
    }

    private fun writeShortLE(v: Int) {
        raf.write(byteArrayOf((v and 0xFF).toByte(), ((v shr 8) and 0xFF).toByte()))
    }

    companion object {
        const val HEADER_BYTES = 44
    }
}
