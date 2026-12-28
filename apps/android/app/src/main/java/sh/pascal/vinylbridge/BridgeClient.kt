package sh.pascal.vinylbridge

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.json.JSONArray
import org.json.JSONObject
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL

/**
 * Thin HTTP client for the Vinyl Bridge REST API. [baseUrl] is e.g.
 * "http://192.0.2.10:80" discovered over mDNS. All calls run on IO.
 */
class BridgeClient(private val baseUrl: String) {

    suspend fun status(): BridgeStatus =
        BridgeStatus.fromJson(getJson("/api/status"))

    suspend fun speakers(): List<Speaker> {
        val obj = getJson("/api/speakers")
        return Speaker.listFromJson(obj.optJSONArray("speakers") ?: JSONArray())
    }

    suspend fun select(speakers: List<Speaker>): BridgeStatus {
        val body = JSONObject().apply {
            put("speakers", JSONArray().apply { speakers.forEach { put(it.toJson()) } })
        }
        return BridgeStatus.fromJson(postJson("/api/select", body))
    }

    suspend fun play(): BridgeStatus = BridgeStatus.fromJson(postJson("/api/play", null))
    suspend fun stop(): BridgeStatus = BridgeStatus.fromJson(postJson("/api/stop", null))

    suspend fun setVolume(db: Double): BridgeStatus {
        val body = JSONObject().apply { put("db", db) }
        return BridgeStatus.fromJson(postJson("/api/volume", body))
    }

    /** CPU/memory stats; [minutes] limits the history window (0 = full). */
    suspend fun stats(minutes: Int = 0): SystemStats {
        val path = if (minutes > 0) "/api/stats?minutes=$minutes" else "/api/stats"
        return SystemStats.fromJson(getJson(path))
    }

    private suspend fun getJson(path: String): JSONObject = withContext(Dispatchers.IO) {
        val conn = open(path, "GET")
        try {
            JSONObject(readResponse(conn))
        } finally {
            conn.disconnect()
        }
    }

    private suspend fun postJson(path: String, body: JSONObject?): JSONObject =
        withContext(Dispatchers.IO) {
            val conn = open(path, "POST")
            try {
                conn.doOutput = true
                conn.setRequestProperty("Content-Type", "application/json")
                conn.outputStream.use { it.write((body?.toString() ?: "{}").toByteArray()) }
                JSONObject(readResponse(conn))
            } finally {
                conn.disconnect()
            }
        }

    private fun open(path: String, method: String): HttpURLConnection {
        val conn = URL(baseUrl + path).openConnection() as HttpURLConnection
        conn.requestMethod = method
        // mDNS browse on the device can take a couple of seconds.
        conn.connectTimeout = 4000
        conn.readTimeout = 10000
        return conn
    }

    private fun readResponse(conn: HttpURLConnection): String {
        val code = conn.responseCode
        val stream = if (code in 200..299) conn.inputStream else conn.errorStream
        val text = stream?.bufferedReader()?.use { it.readText() } ?: ""
        if (code !in 200..299) {
            throw IOException("HTTP $code: $text")
        }
        return text
    }
}
