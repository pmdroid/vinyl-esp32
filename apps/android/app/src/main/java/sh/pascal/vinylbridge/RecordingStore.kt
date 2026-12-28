package sh.pascal.vinylbridge

import android.content.Context
import android.os.Environment
import java.io.File
import java.io.RandomAccessFile

/** A recorded WAV on disk plus the bits the UI shows. */
data class Recording(
    val file: File,
    val name: String,
    val sizeBytes: Long,
    val durationSec: Double,
    val modified: Long,
)

/**
 * Owns the folder of recorded WAVs (app-specific external Music dir, so no
 * runtime storage permission is needed) and reads back basic metadata.
 */
object RecordingStore {

    /** Where recordings live. Created on first use. */
    fun dir(context: Context): File {
        val base = context.getExternalFilesDir(Environment.DIRECTORY_MUSIC)
            ?: context.filesDir
        return File(base, "recordings").apply { mkdirs() }
    }

    fun list(context: Context): List<Recording> =
        dir(context).listFiles { f -> f.isFile && f.name.endsWith(".wav") }
            ?.map { describe(it) }
            ?.sortedByDescending { it.modified }
            ?: emptyList()

    fun delete(file: File): Boolean = file.delete()

    private fun describe(f: File): Recording {
        val (rate, ch, bits) = readFmt(f)
        val blockAlign = ch * (bits / 8)
        val dataBytes = (f.length() - WavFile.HEADER_BYTES).coerceAtLeast(0)
        val dur = if (rate > 0 && blockAlign > 0)
            dataBytes.toDouble() / (rate.toLong() * blockAlign) else 0.0
        return Recording(f, f.name, f.length(), dur, f.lastModified())
    }

    /** Pull sampleRate/channels/bits out of the canonical 44-byte header. */
    private fun readFmt(f: File): Triple<Int, Int, Int> = runCatching {
        RandomAccessFile(f, "r").use { raf ->
            val h = ByteArray(WavFile.HEADER_BYTES)
            if (raf.read(h) < WavFile.HEADER_BYTES) return Triple(48_000, 2, 24)
            fun le16(o: Int) = (h[o].toInt() and 0xFF) or ((h[o + 1].toInt() and 0xFF) shl 8)
            fun le32(o: Int) = (h[o].toInt() and 0xFF) or ((h[o + 1].toInt() and 0xFF) shl 8) or
                ((h[o + 2].toInt() and 0xFF) shl 16) or ((h[o + 3].toInt() and 0xFF) shl 24)
            Triple(le32(24), le16(22), le16(34))
        }
    }.getOrDefault(Triple(48_000, 2, 24))
}
