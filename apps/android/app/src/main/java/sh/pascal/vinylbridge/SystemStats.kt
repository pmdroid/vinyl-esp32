package sh.pascal.vinylbridge

import org.json.JSONArray
import org.json.JSONObject

/** One recorded point from the bridge's rolling history. */
data class StatSample(
    /** Device uptime, in seconds, when the sample was taken. */
    val t: Int,
    /** CPU load percent at that point, or -1 if unavailable. */
    val cpu: Int,
    /** Free internal heap, bytes. */
    val heap: Long,
    /** Free PSRAM, bytes (0 if no PSRAM). */
    val psram: Long
)

/** Snapshot of GET /api/stats: live CPU/memory plus the recorded history. */
data class SystemStats(
    val uptimeS: Int,
    val intervalS: Int,
    val windowS: Int,
    val cpuPct: Int,
    val internalFree: Long,
    val internalMin: Long,
    val internalLargest: Long,
    val psramFree: Long,
    val psramTotal: Long,
    val history: List<StatSample>
) {
    companion object {
        fun fromJson(o: JSONObject): SystemStats {
            val heap = o.optJSONObject("heap") ?: JSONObject()
            val arr = o.optJSONArray("history") ?: JSONArray()
            val hist = (0 until arr.length()).map { i ->
                val s = arr.getJSONObject(i)
                StatSample(
                    t = s.optInt("t"),
                    cpu = s.optInt("cpu", -1),
                    heap = s.optLong("heap"),
                    psram = s.optLong("psram")
                )
            }
            return SystemStats(
                uptimeS = o.optInt("uptime_s"),
                intervalS = o.optInt("interval_s", 5),
                windowS = o.optInt("window_s"),
                cpuPct = o.optInt("cpu_pct", -1),
                internalFree = heap.optLong("internal_free"),
                internalMin = heap.optLong("internal_min"),
                internalLargest = heap.optLong("internal_largest"),
                psramFree = heap.optLong("psram_free"),
                psramTotal = heap.optLong("psram_total"),
                history = hist
            )
        }
    }
}
