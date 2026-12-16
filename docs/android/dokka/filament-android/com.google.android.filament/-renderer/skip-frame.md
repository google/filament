//[filament-android](../../../index.md)/[com.google.android.filament](../index.md)/[Renderer](index.md)/[skipFrame](skip-frame.md)

# skipFrame

[main]\
open fun [skipFrame](skip-frame.md)()

Call skipFrame when momentarily skipping frames, for instance if the content of the scene doesn't change.

#### See also

| |
|---|
| [Renderer.SkipFrameHint](-skip-frame-hint/index.md) |

[main]\
open fun [skipFrame](skip-frame.md)(vsyncSteadyClockTimeNano: [Long](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-long/index.html))

Call skipFrame when momentarily skipping frames, for instance if the content of the scene doesn't change.

#### Parameters

main

| | |
|---|---|
| vsyncSteadyClockTimeNano | VSYNC timestamp in nanoseconds, or 0 if unavailable. |

#### See also

| |
|---|
| [Renderer.SkipFrameHint](-skip-frame-hint/index.md) |

[main]\
open fun [skipFrame](skip-frame.md)(vsyncSteadyClockTimeNano: [Long](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-long/index.html), hint: [Renderer.SkipFrameHint](-skip-frame-hint/index.md))

Call skipFrame when momentarily skipping frames, for instance if the content of the scene doesn't change.

#### Parameters

main

| | |
|---|---|
| vsyncSteadyClockTimeNano | VSYNC timestamp in nanoseconds, or 0 if unavailable. |
| hint | Intent hint guiding transient cache eviction and background work. |

#### See also

| |
|---|
| [Renderer.SkipFrameHint](-skip-frame-hint/index.md) |
