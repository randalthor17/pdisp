package dev.pdisp

/** Which of the panel's display modes to run for a stream of a given rate. Pure, so it can be tested on its own (src/test). */
object RefreshPolicy {
    data class Mode(val id: Int, val hz: Float)

    /**
     * The mode whose rate shows every picture for the same number of refreshes, so none lands on an uneven slot:
     *  1. the stream's own rate;
     *  2. else the lowest rate that is a whole multiple of it (a 60 Hz stream on a panel with 120 but not 60);
     *  3. else the lowest rate above it (some pictures then last a refresh longer: a hint to the user that the panel lacks the mode);
     *  4. else the highest the panel has.
     * `streamMhz` is the stream's rate in millihertz; null when the panel reports no modes.
     */
    fun pick(modes: List<Mode>, streamMhz: Int): Mode? {
        if (modes.isEmpty() || streamMhz <= 0) return null
        val stream = streamMhz / 1000f
        modes.filter { kotlin.math.abs(it.hz - stream) < 0.5f }.minByOrNull { kotlin.math.abs(it.hz - stream) }?.let { return it }
        modes.filter { it.hz > stream && kotlin.math.abs(it.hz / stream - Math.round(it.hz / stream)) < 0.02f }.minByOrNull { it.hz }?.let { return it }
        modes.filter { it.hz > stream }.minByOrNull { it.hz }?.let { return it }
        return modes.maxByOrNull { it.hz }
    }
}
