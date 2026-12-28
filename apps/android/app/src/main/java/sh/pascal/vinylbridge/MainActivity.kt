package sh.pascal.vinylbridge

import android.os.Bundle
import android.view.View
import android.widget.SeekBar
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.updatePadding
import androidx.lifecycle.lifecycleScope
import androidx.recyclerview.widget.LinearLayoutManager
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import sh.pascal.vinylbridge.databinding.ActivityMainBinding

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private lateinit var discovery: DeviceDiscovery
    private val adapter = SpeakerAdapter()

    private var client: BridgeClient? = null
    private var baseUrl: String? = null
    private var deviceName: String = "Vinyl Bridge"
    private var lastTargets: List<Speaker> = emptyList()
    private var statsJob: Job? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        // Edge-to-edge is enforced on Android 15+: pad the root by the status
        // bar / camera cutout (top) and nav bar / gesture area (bottom) so
        // content isn't clipped behind them.
        val base = (16 * resources.displayMetrics.density).toInt()
        ViewCompat.setOnApplyWindowInsetsListener(binding.root) { v, insets ->
            val bars = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or
                    WindowInsetsCompat.Type.displayCutout()
            )
            v.updatePadding(
                left = base + bars.left,
                top = base + bars.top,
                right = base + bars.right,
                bottom = base + bars.bottom
            )
            insets
        }

        binding.speakerList.layoutManager = LinearLayoutManager(this)
        binding.speakerList.adapter = adapter

        binding.scanButton.setOnClickListener { scanSpeakers() }
        binding.playSelectedButton.setOnClickListener { playSelected() }
        binding.stopButton.setOnClickListener { stop() }
        binding.statsButton.setOnClickListener { toggleStats() }
        // Recordings work offline too (browse/play saved files), so this is
        // always available; recording itself needs the discovered bridge URL.
        binding.recordingsButton.setOnClickListener {
            RecordingsActivity.start(this, baseUrl)
        }
        setControlsEnabled(false)

        binding.volumeBar.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(sb: SeekBar, progress: Int, fromUser: Boolean) {
                binding.volumeLabel.text = getString(R.string.volume) + ": ${progress - 30} dB"
            }

            override fun onStartTrackingTouch(sb: SeekBar) {}
            override fun onStopTrackingTouch(sb: SeekBar) {
                val db = (sb.progress - 30).toDouble()
                val c = client ?: return
                lifecycleScope.launch {
                    runCatching { c.setVolume(db) }
                        .onSuccess { applyStatus(it) }
                        .onFailure { toast("Volume failed: ${it.message}") }
                }
            }
        })

        discovery = DeviceDiscovery(this) { name, baseUrl ->
            runOnUiThread { onDeviceFound(name, baseUrl) }
        }
    }

    override fun onStart() {
        super.onStart()
        if (client == null) {
            binding.statusText.text = getString(R.string.searching)
            discovery.start()
        }
    }

    override fun onStop() {
        super.onStop()
        discovery.stop()
        statsJob?.cancel()
        statsJob = null
    }

    private fun onDeviceFound(name: String, baseUrl: String) {
        if (client != null) return
        deviceName = name
        this.baseUrl = baseUrl
        client = BridgeClient(baseUrl)
        discovery.stop()
        setControlsEnabled(true)
        binding.subStatusText.text = baseUrl
        refreshStatus()
        scanSpeakers()
    }

    private fun refreshStatus() {
        val c = client ?: return
        lifecycleScope.launch {
            runCatching { c.status() }
                .onSuccess { applyStatus(it) }
                .onFailure { toast("Status failed: ${it.message}") }
        }
    }

    private fun scanSpeakers() {
        val c = client ?: return toast("No device yet")
        binding.statusText.text = "Scanning for speakers…"
        lifecycleScope.launch {
            runCatching { c.speakers() }
                .onSuccess { speakers ->
                    adapter.submit(speakers, lastTargets)
                    binding.statusText.text = "$deviceName — ${speakers.size} speaker(s) found"
                }
                .onFailure { toast("Scan failed: ${it.message}") }
        }
    }

    private fun playSelected() {
        val c = client ?: return
        val chosen = adapter.selectedSpeakers()
        if (chosen.isEmpty()) return toast("Select at least one speaker")
        lifecycleScope.launch {
            runCatching {
                c.select(chosen)
                c.play()
            }.onSuccess { applyStatus(it) }
                .onFailure { toast("Play failed: ${it.message}") }
        }
    }

    private fun stop() {
        val c = client ?: return
        lifecycleScope.launch {
            runCatching { c.stop() }
                .onSuccess { applyStatus(it) }
                .onFailure { toast("Stop failed: ${it.message}") }
        }
    }

    /** Toggle the live stats panel. While shown, poll /api/stats every 5s
     * (the bridge samples at that cadence) and render the rolling window. */
    private fun toggleStats() {
        if (statsJob?.isActive == true) {
            statsJob?.cancel()
            statsJob = null
            binding.statsText.visibility = View.GONE
            binding.statsButton.text = getString(R.string.show_stats)
            return
        }
        val c = client ?: return toast("No device yet")
        binding.statsText.visibility = View.VISIBLE
        binding.statsButton.text = getString(R.string.hide_stats)
        statsJob = lifecycleScope.launch {
            while (isActive) {
                runCatching { c.stats(STATS_WINDOW_MIN) }
                    .onSuccess { binding.statsText.text = formatStats(it) }
                    .onFailure { binding.statsText.text = "stats error: ${it.message}" }
                delay(5_000)
            }
        }
    }

    private fun formatStats(s: SystemStats): String {
        fun kb(b: Long) = "${b / 1024} KB"
        val cpus = s.history.mapNotNull { if (it.cpu >= 0) it.cpu else null }
        val cpuAvg = if (cpus.isNotEmpty()) cpus.average().toInt() else -1
        val cpuMax = cpus.maxOrNull() ?: -1
        val heapHistMin = s.history.minOfOrNull { it.heap } ?: s.internalFree
        val win = s.windowS / 60
        val cpuNow = if (s.cpuPct >= 0) "${s.cpuPct}%" else "n/a"
        val spark = sparkline(cpus.takeLast(60))
        return buildString {
            appendLine("CPU  now $cpuNow   avg ${cpuAvg}%   max ${cpuMax}%   (${win} min)")
            if (spark.isNotEmpty()) appendLine("     $spark")
            appendLine("Heap ${kb(s.internalFree)} free   min ${kb(s.internalMin)}   hist-min ${kb(heapHistMin)}")
            appendLine("     largest block ${kb(s.internalLargest)}")
            if (s.psramTotal > 0) appendLine("PSRAM ${kb(s.psramFree)} / ${kb(s.psramTotal)} free")
            append("uptime ${fmtUptime(s.uptimeS)}")
        }
    }

    /** Unicode block sparkline of CPU%, one cell per sample (0..100 -> ▁..█). */
    private fun sparkline(values: List<Int>): String {
        if (values.isEmpty()) return ""
        val bars = "▁▂▃▄▅▆▇█"
        return values.joinToString("") { v ->
            bars[v.coerceIn(0, 100) * (bars.length - 1) / 100].toString()
        }
    }

    private fun fmtUptime(s: Int): String {
        val h = s / 3600; val m = (s % 3600) / 60; val sec = s % 60
        return when {
            h > 0 -> "${h}h ${m}m"
            m > 0 -> "${m}m ${sec}s"
            else -> "${sec}s"
        }
    }

    private fun applyStatus(it: BridgeStatus?) {
        if (it == null) return
        lastTargets = it.targets
        val state = if (it.streaming) "▶ streaming" else "■ idle"
        val on = if (it.targets.isEmpty()) "no speakers" else
            it.targets.joinToString(" + ") { t -> t.name }
        binding.statusText.text = "${it.name} — $state"
        binding.subStatusText.text = "On: $on"
        val progress = (it.volumeDb + 30).toInt().coerceIn(0, 30)
        binding.volumeBar.progress = progress
        binding.volumeLabel.text = getString(R.string.volume) + ": ${progress - 30} dB"
    }

    private fun setControlsEnabled(enabled: Boolean) {
        binding.scanButton.isEnabled = enabled
        binding.playSelectedButton.isEnabled = enabled
        binding.stopButton.isEnabled = enabled
        binding.volumeBar.isEnabled = enabled
        binding.statsButton.isEnabled = enabled
    }

    private fun toast(msg: String) {
        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
    }

    companion object {
        /** History window requested from /api/stats (the bridge retains 10 min). */
        private const val STATS_WINDOW_MIN = 10
    }
}
