package sh.pascal.vinylbridge

import org.json.JSONArray
import org.json.JSONObject

/** Speaker type: AirPlay or Chromecast. */
enum class SpeakerType(val json: String) {
    AIRPLAY("airplay"),
    CHROMECAST("chromecast");

    companion object {
        fun fromJson(s: String?): SpeakerType = when (s) {
            "chromecast" -> CHROMECAST
            else -> AIRPLAY
        }
    }
}

/** One speaker discovered by the bridge (AirPlay receiver or Chromecast device). */
data class Speaker(
    val name: String,
    val ip: String,
    val deviceId: String,
    val port: Int,
    val type: SpeakerType,
    val model: String?,
    /** Chromecast device type: "audio", "video", "speaker", "display". */
    val castType: String?,
    /** Chromecast Cast protocol port (usually 8009). */
    val castPort: Int,
    /** Shared tight-sync id: receivers with the same non-empty tsid are a
     * stereo pair configured in the Home app. AirPlay only. */
    val tsid: String?,
    /** Group id this receiver leads (when [leader]). */
    val gid: String?,
    /** Parent group id: a HomePod slaved to an Apple TV carries the TV's gid. */
    val pgid: String?,
    val leader: Boolean
) {
    val isAppleTv: Boolean get() = model?.startsWith("AppleTV", ignoreCase = true) == true
    val isHomePod: Boolean get() = model?.startsWith("AudioAccessory", ignoreCase = true) == true
    val isChromecast: Boolean get() = type == SpeakerType.CHROMECAST

    fun toJson(): JSONObject = JSONObject().apply {
        put("name", name)
        put("ip", ip)
        put("device_id", deviceId)
        put("port", port)
        put("type", type.json)
        put("cast_port", castPort)
        put("cast_type", castType ?: "")
    }

    companion object {
        fun fromJson(o: JSONObject): Speaker = Speaker(
            name = o.optString("name", "Speaker"),
            ip = o.optString("ip", ""),
            deviceId = o.optString("device_id", ""),
            port = o.optInt("port", if (SpeakerType.fromJson(o.optString("type")) == SpeakerType.CHROMECAST) 8009 else 7000),
            type = SpeakerType.fromJson(o.optString("type")),
            model = if (o.has("model")) o.optString("model") else null,
            castType = o.optString("cast_type", "").ifEmpty { null },
            castPort = o.optInt("cast_port", 8009),
            tsid = o.optString("tsid", "").ifEmpty { null },
            gid = o.optString("gid", "").ifEmpty { null },
            pgid = o.optString("pgid", "").ifEmpty { null },
            leader = o.optBoolean("leader", false)
        )

        fun listFromJson(arr: JSONArray): List<Speaker> =
            (0 until arr.length()).map { fromJson(arr.getJSONObject(it)) }
    }
}

/** Snapshot of the bridge's /api/status. */
data class BridgeStatus(
    val name: String,
    val streaming: Boolean,
    val volumeDb: Double,
    val targets: List<Speaker>
) {
    companion object {
        fun fromJson(o: JSONObject): BridgeStatus = BridgeStatus(
            name = o.optString("name", "Vinyl Bridge"),
            streaming = o.optBoolean("streaming", false),
            volumeDb = o.optDouble("volume_db", -15.0),
            targets = Speaker.listFromJson(o.optJSONArray("targets") ?: JSONArray())
        )
    }
}
