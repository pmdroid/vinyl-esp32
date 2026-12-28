package sh.pascal.vinylbridge

import android.view.LayoutInflater
import android.view.ViewGroup
import android.widget.Toast
import androidx.recyclerview.widget.RecyclerView
import sh.pascal.vinylbridge.databinding.ItemSpeakerBinding

/**
 * Lists speakers as rows (single receiver or a folded stereo pair) with a
 * checkbox each. The bridge streams to at most 2 receivers, so selection is
 * capped at 2 device slots: two singles, or one stereo pair.
 */
class SpeakerAdapter : RecyclerView.Adapter<SpeakerAdapter.VH>() {

    private val rows = mutableListOf<SpeakerRow>()
    private val selectedKeys = mutableSetOf<String>()

    fun submit(speakers: List<Speaker>, preselect: List<Speaker>) {
        rows.clear()
        rows.addAll(groupSpeakers(speakers))

        // Re-apply any prior selection whose members still exist, by device id.
        val preIds = preselect.map { it.deviceId.lowercase() }.toSet()
        selectedKeys.clear()
        var slots = 0
        for (row in rows) {
            val allChosen = row.members.isNotEmpty() &&
                row.members.all { it.deviceId.lowercase() in preIds }
            if (allChosen && slots + row.members.size <= MAX) {
                selectedKeys.add(row.key)
                slots += row.members.size
            }
        }
        notifyDataSetChanged()
    }

    /** Flattened receivers for the current selection (1 or 2). */
    fun selectedSpeakers(): List<Speaker> =
        rows.filter { it.key in selectedKeys }.flatMap { it.members }

    private fun selectedSlots(): Int =
        rows.filter { it.key in selectedKeys }.sumOf { it.members.size }

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): VH {
        val binding = ItemSpeakerBinding.inflate(
            LayoutInflater.from(parent.context), parent, false
        )
        return VH(binding)
    }

    override fun getItemCount() = rows.size

    override fun onBindViewHolder(holder: VH, position: Int) {
        val row = rows[position]
        holder.binding.speakerName.text = row.title
        holder.binding.speakerMeta.text = row.subtitle
        holder.binding.speakerCheck.isChecked = row.key in selectedKeys

        holder.itemView.setOnClickListener {
            if (row.key in selectedKeys) {
                selectedKeys.remove(row.key)
                notifyItemChanged(position)
                return@setOnClickListener
            }
            if (selectedSlots() + row.members.size > MAX) {
                // Doesn't fit alongside the current selection: replace it.
                if (row.members.size > MAX) {
                    Toast.makeText(
                        holder.itemView.context,
                        "Too many speakers in this group",
                        Toast.LENGTH_SHORT
                    ).show()
                    return@setOnClickListener
                }
                selectedKeys.clear()
            }
            selectedKeys.add(row.key)
            notifyDataSetChanged()
        }
    }

    class VH(val binding: ItemSpeakerBinding) : RecyclerView.ViewHolder(binding.root)

    companion object {
        const val MAX = 2
    }
}
