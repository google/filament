//[filament-android](../../../../../index.md)/[com.google.android.filament](../../../index.md)/[Renderer](../../index.md)/[SkipFrameHint](../index.md)/[DISPLAY_STUFFED](index.md)

# DISPLAY_STUFFED

[main]\
[DISPLAY_STUFFED](index.md)

The frame is skipped because the display queue is stuffed or the GPU has fallen behind (see FramePacer::PacingStatus::DISPLAY_STUFFED and hasGpuFallenBehind()). 

Transient caches are kept warm for the next rendered frame, and amortized asynchronous operations are deferred to avoid adding GPU load while the pipeline drains.
