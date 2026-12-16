//[filament-android](../../../../../index.md)/[com.google.android.filament](../../../index.md)/[Renderer](../../index.md)/[SkipFrameHint](../index.md)/[SPURIOUS](index.md)

# SPURIOUS

[main]\
[SPURIOUS](index.md)

The frame is skipped on a spurious VSYNC tick, such as when pacing below the display refresh rate (see FramePacer::FrameStatus::SKIPPED_SPURIOUS). 

Transient caches are kept warm for the next rendered frame, and queued asynchronous operations continue to run.
