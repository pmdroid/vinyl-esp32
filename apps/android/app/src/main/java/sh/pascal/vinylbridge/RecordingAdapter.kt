package sh.pascal.vinylbridge

import android.view.LayoutInflater
import android.view.ViewGroup
import java.util.Locale
import androidx.recyclerview.widget.RecyclerView
import sh.pascal.vinylbridge.databinding.ItemRecordingBinding

/** Lists recorded WAV tracks; tap a row to play, or use its delete button. */
class RecordingAdapter(
    private val onPlay: (Recording) -> Unit,
    private val onDelete: (Recording) -> Unit,
) : RecyclerView.Adapter<RecordingAdapter.VH>() {

    private val items = mutableListOf<Recording>()

    fun submit(list: List<Recording>) {
        items.clear()
        items.addAll(list)
        notifyDataSetChanged()
    }

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): VH {
        val binding = ItemRecordingBinding.inflate(
            LayoutInflater.from(parent.context), parent, false
        )
        return VH(binding)
    }

    override fun getItemCount() = items.size

    override fun onBindViewHolder(holder: VH, position: Int) {
        val r = items[position]
        holder.binding.recName.text = r.name
        holder.binding.recMeta.text = meta(r)
        holder.itemView.setOnClickListener { onPlay(r) }
        holder.binding.deleteButton.setOnClickListener { onDelete(r) }
    }

    private fun meta(r: Recording): String {
        val mb = r.sizeBytes / (1024.0 * 1024.0)
        return String.format(Locale.US, "%s · %.1f MB", fmtDuration(r.durationSec), mb)
    }

    class VH(val binding: ItemRecordingBinding) : RecyclerView.ViewHolder(binding.root)
}

fun fmtDuration(sec: Double): String {
    val total = sec.toInt()
    val m = total / 60
    val s = total % 60
    return String.format(Locale.US, "%d:%02d", m, s)
}
