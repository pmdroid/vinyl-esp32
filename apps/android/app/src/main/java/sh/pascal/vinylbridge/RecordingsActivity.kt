package sh.pascal.vinylbridge

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.view.View
import android.view.WindowManager
import android.widget.SeekBar
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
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
import sh.pascal.vinylbridge.databinding.ActivityRecordingsBinding
import java.io.File

/**
 * Recording + playback screen. The [CaptureRecorder] runs independently of this
 * Activity (it's a singleton), so a recording keeps going if the screen is
 * recreated; here we just drive it and review the resulting WAV tracks.
 */
class RecordingsActivity : AppCompatActivity() {

    private lateinit var binding: ActivityRecordingsBinding
    private lateinit var player: WavPlayer
    private val adapter = RecordingAdapter(onPlay = ::playFile, onDelete = ::deleteFile)

    private var baseUrl: String? = null
    private var statusJob: Job? = null
    private var userSeeking = false
    private var loadedTitle: String = ""

    private val pickFile =
        registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
            if (uri != null) playUri(uri)
        }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityRecordingsBinding.inflate(layoutInflater)
        setContentView(binding.root)

        val base = (16 * resources.displayMetrics.density).toInt()
        ViewCompat.setOnApplyWindowInsetsListener(binding.root) { v, insets ->
            val bars = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or
                    WindowInsetsCompat.Type.displayCutout()
            )
            v.updatePadding(
                left = base + bars.left, top = base + bars.top,
                right = base + bars.right, bottom = base + bars.bottom
            )
            insets
        }

        baseUrl = intent.getStringExtra(EXTRA_BASE_URL)
        binding.recordSubStatus.text = baseUrl ?: "Not connected to a bridge"

        binding.recordingList.layoutManager = LinearLayoutManager(this)
        binding.recordingList.adapter = adapter

        player = WavPlayer(this)
        player.onProgress = { pos, dur, playing -> runOnUiThread { onProgress(pos, dur, playing) } }
        player.onCompletion = { runOnUiThread { onCompletion() } }

        binding.recordButton.setOnClickListener { toggleRecording() }
        binding.openFileButton.setOnClickListener {
            pickFile.launch(arrayOf("audio/x-wav", "audio/wav", "audio/*"))
        }
        binding.playPauseButton.setOnClickListener {
            player.pauseToggle()
        }
        binding.playerStopButton.setOnClickListener { stopPlayback() }

        binding.playerSeek.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(sb: SeekBar, p: Int, fromUser: Boolean) {}
            override fun onStartTrackingTouch(sb: SeekBar) { userSeeking = true }
            override fun onStopTrackingTouch(sb: SeekBar) {
                userSeeking = false
                if (player.isLoaded) player.seekTo(sb.progress / 1000.0 * player.durationSec)
            }
        })

        CaptureRecorder.onTrackFinalized = { runOnUiThread { refreshList() } }
        refreshList()
    }

    override fun onStart() {
        super.onStart()
        statusJob = lifecycleScope.launch {
            while (isActive) {
                renderRecorderStatus(CaptureRecorder.snapshot())
                delay(250)
            }
        }
    }

    override fun onStop() {
        super.onStop()
        statusJob?.cancel()
        statusJob = null
    }

    override fun onDestroy() {
        super.onDestroy()
        player.release()
        // Note: the recorder is intentionally NOT stopped here so it keeps
        // capturing in the background.
    }

    private fun toggleRecording() {
        if (CaptureRecorder.isActive) {
            CaptureRecorder.stop()
            window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        } else {
            val url = baseUrl ?: return toast("No bridge connection")
            CaptureRecorder.arm(url, RecordingStore.dir(this))
            window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        }
    }

    private fun renderRecorderStatus(s: CaptureRecorder.State) {
        binding.recordButton.text = getString(
            if (s.armed) R.string.stop_recording else R.string.start_recording
        )
        s.error?.let {
            binding.recordStatus.text = "error: $it"
            return
        }
        if (!s.armed) {
            binding.recordStatus.text = if (s.trackCount > 0)
                "Idle — ${s.trackCount} track(s) this session" else "Idle"
            return
        }
        val meter = levelMeter(s.levelDb)
        binding.recordStatus.text = if (s.recording) {
            "● REC track ${s.trackCount}  ${fmtDuration(s.currentTrackSec)}\n" +
                "  ${s.levelDb.toInt()} dB $meter"
        } else {
            "○ listening for audio…  tracks ${s.trackCount}\n" +
                "  ${s.levelDb.toInt()} dB $meter"
        }
    }

    /** Rough 20-cell meter from -60..0 dBFS. */
    private fun levelMeter(db: Double): String {
        val cells = 20
        val filled = (((db + 60.0) / 60.0) * cells).toInt().coerceIn(0, cells)
        return "[" + "█".repeat(filled) + "░".repeat(cells - filled) + "]"
    }

    private fun refreshList() {
        val list = RecordingStore.list(this)
        adapter.submit(list)
        binding.emptyHint.visibility = if (list.isEmpty()) View.VISIBLE else View.GONE
    }

    private fun playFile(r: Recording) {
        loadedTitle = r.name
        runCatching { player.play(r.file) }
            .onSuccess { onLoaded(r.name) }
            .onFailure { toast("Play failed: ${it.message}") }
    }

    private fun playUri(uri: Uri) {
        val name = uri.lastPathSegment ?: "external.wav"
        loadedTitle = name
        runCatching { player.play(uri) }
            .onSuccess { onLoaded(name) }
            .onFailure { toast("Play failed: ${it.message}") }
    }

    private fun onLoaded(name: String) {
        binding.nowPlaying.text = name
        binding.playerSeek.isEnabled = true
        binding.playPauseButton.isEnabled = true
        binding.playerStopButton.isEnabled = true
        binding.durTime.text = fmtDuration(player.durationSec)
    }

    private fun onProgress(pos: Double, dur: Double, playing: Boolean) {
        if (!userSeeking && dur > 0) {
            binding.playerSeek.progress = (pos / dur * 1000).toInt().coerceIn(0, 1000)
        }
        binding.posTime.text = fmtDuration(pos)
        binding.durTime.text = fmtDuration(dur)
        binding.playPauseButton.text = getString(if (playing) R.string.pause else R.string.play)
    }

    private fun onCompletion() {
        binding.playerSeek.progress = 0
        binding.posTime.text = "0:00"
        binding.playPauseButton.text = getString(R.string.play)
    }

    private fun stopPlayback() {
        player.stop()
        binding.nowPlaying.text = getString(R.string.nothing_playing)
        binding.playerSeek.isEnabled = false
        binding.playPauseButton.isEnabled = false
        binding.playerStopButton.isEnabled = false
        binding.playerSeek.progress = 0
        binding.posTime.text = "0:00"
        binding.durTime.text = "0:00"
    }

    private fun deleteFile(r: Recording) {
        if (loadedTitle == r.name) stopPlayback()
        RecordingStore.delete(r.file)
        refreshList()
    }

    private fun toast(msg: String) = Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()

    companion object {
        const val EXTRA_BASE_URL = "base_url"

        fun start(activity: AppCompatActivity, baseUrl: String?) {
            activity.startActivity(
                Intent(activity, RecordingsActivity::class.java)
                    .putExtra(EXTRA_BASE_URL, baseUrl)
            )
        }
    }
}
