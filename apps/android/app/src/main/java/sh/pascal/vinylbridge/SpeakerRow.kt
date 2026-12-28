package sh.pascal.vinylbridge

/**
 * A selectable row in the speaker list: either a single AirPlay receiver or a
 * stereo pair (two receivers sharing a tsid) folded into one entry.
 */
data class SpeakerRow(
    val title: String,
    val subtitle: String,
    val members: List<Speaker>,
    val isStereoPair: Boolean
) {
    /** Stable identity across rescans, from the member device ids. */
    val key: String get() = members.map { it.deviceId.lowercase() }.sorted().joinToString(",")
}

/** Trailing " (2)", " (3)" … that Apple appends to duplicate speaker names. */
private val DUP_SUFFIX = Regex(" \\(\\d+\\)$")

/**
 * Fold a flat speaker list into rows:
 *  1. Home-theater groups — an Apple-TV-style leader whose speakers are
 *     HomePods (members carry pgid == leader.gid). Shown as the leader, but
 *     selection streams directly to the HomePod members, ignoring the TV.
 *  2. Stereo pairs — two receivers sharing a tsid.
 *  3. Chromecast groups — devices sharing a cast group (multi-room audio).
 *  4. Everything else as single rows.
 */
fun groupSpeakers(speakers: List<Speaker>): List<SpeakerRow> {
    val rows = mutableListOf<SpeakerRow>()
    val handled = mutableSetOf<String>() // device ids already placed in a row
    fun id(s: Speaker) = s.deviceId.lowercase()

    // Separate AirPlay and Chromecast speakers for independent grouping
    val (airplay, chromecast) = speakers.partition { !it.isChromecast }

    // Phase 1: home-theater groups. An Apple TV and one or more HomePods that
    // share a gid are one home-theater setup. We never stream to the Apple TV
    // (it's a video device); the actual speakers are the HomePods, so the row
    // is labelled with the TV but its members — the playback targets — are the
    // HomePods. Done first so it wins over plain tsid pairing regardless of
    // discovery order. (igl/leader rotates and can't be relied on.)
    for (tv in airplay) {
        if (id(tv) in handled || !tv.isAppleTv || tv.gid == null) continue
        val homepods = airplay.filter {
            it.gid == tv.gid && it.isHomePod && id(it) !in handled
        }
        if (homepods.isEmpty()) continue
        handled.add(id(tv))
        homepods.forEach { handled.add(id(it)) }
        rows.add(
            SpeakerRow(
                title = tv.name,
                subtitle = listOfNotNull(tv.model, "plays on ${pairName(homepods)}")
                    .joinToString("  ·  "),
                members = homepods.sortedByDescending { it.leader },
                isStereoPair = homepods.size >= 2
            )
        )
    }

    // Phase 2: stereo pairs by tsid, then singles.
    val handledTsid = mutableSetOf<String>()
    for (sp in airplay) {
        if (id(sp) in handled) continue
        val tsid = sp.tsid
        if (tsid == null) {
            rows.add(airplaySingleRow(sp))
            continue
        }
        if (tsid in handledTsid) continue
        handledTsid.add(tsid)

        val members = airplay.filter { it.tsid == tsid && id(it) !in handled }
        if (members.size < 2) {
            rows.add(airplaySingleRow(sp))
        } else {
            rows.add(
                SpeakerRow(
                    title = pairName(members),
                    subtitle = "Stereo pair · ${members.size} speakers",
                    members = members.sortedByDescending { it.leader },
                    isStereoPair = true
                )
            )
        }
    }

    // Phase 3: Chromecast devices — group by castType for display, singles
    // for selection (the Cast receiver handles multi-room natively).
    for (cc in chromecast.sortedBy { it.castType ?: "audio" }) {
        rows.add(chromecastSingleRow(cc))
    }

    return rows
}

private fun airplaySingleRow(sp: Speaker) = SpeakerRow(
    title = sp.name,
    subtitle = listOfNotNull(sp.model, sp.ip).joinToString("  ·  "),
    members = listOf(sp),
    isStereoPair = false
)

private fun chromecastSingleRow(cc: Speaker) = SpeakerRow(
    title = cc.name,
    subtitle = listOfNotNull(
        "Chromecast", cc.castType, cc.ip
    ).joinToString("  ·  "),
    members = listOf(cc),
    isStereoPair = false
)

private fun pairName(members: List<Speaker>): String {
    val cleaned = members.map { it.name.replace(DUP_SUFFIX, "").trim() }
    return cleaned.firstOrNull { it.isNotBlank() } ?: members.first().name
}
