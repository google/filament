//[filament-android](../../../../index.md)/[com.google.android.filament](../../index.md)/[Renderer](../index.md)/[SkipFrameHint](index.md)

# SkipFrameHint

enum [SkipFrameHint](index.md)

Hints informing Filament why a frame is being skipped so it can adjust cache eviction and asynchronous background work accordingly.

#### See also

| |
|---|
| skipFrame |

## Entries

| | |
|---|---|
| [IDLE](-i-d-l-e/index.md) | [main]<br>[IDLE](-i-d-l-e/index.md)<br>The client is temporarily idle (for example, when scene content has not changed). |
| [SPURIOUS](-s-p-u-r-i-o-u-s/index.md) | [main]<br>[SPURIOUS](-s-p-u-r-i-o-u-s/index.md)<br>The frame is skipped on a spurious VSYNC tick, such as when pacing below the display refresh rate (see FramePacer::FrameStatus::SKIPPED_SPURIOUS). |
| [DISPLAY_STUFFED](-d-i-s-p-l-a-y_-s-t-u-f-f-e-d/index.md) | [main]<br>[DISPLAY_STUFFED](-d-i-s-p-l-a-y_-s-t-u-f-f-e-d/index.md)<br>The frame is skipped because the display queue is stuffed or the GPU has fallen behind (see FramePacer::PacingStatus::DISPLAY_STUFFED and hasGpuFallenBehind()). |
| [RECLAIM_MEMORY](-r-e-c-l-a-i-m_-m-e-m-o-r-y/index.md) | [main]<br>[RECLAIM_MEMORY](-r-e-c-l-a-i-m_-m-e-m-o-r-y/index.md)<br>The client is stopping rendering and wants unused transient caches (such as FrameGraph textures and staging buffers) evicted immediately without blocking. |

## Functions

| Name | Summary |
|---|---|
| [toFilamentNative](to-filament-native.md) | [main]<br>open fun [toFilamentNative](to-filament-native.md)(): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) |
| [valueOf](value-of.md) | [main]<br>open fun [valueOf](value-of.md)(name: [String](https://developer.android.com/reference/kotlin/java/lang/String.html)): [Renderer.SkipFrameHint](index.md)<br>Returns the enum constant of this type with the specified name. The string must match exactly an identifier used to declare an enum constant in this type. (Extraneous whitespace characters are not permitted.) |
| [values](values.md) | [main]<br>open fun [values](values.md)(): [Array](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-array/index.html)&lt;[Renderer.SkipFrameHint](index.md)&gt;<br>Returns an array containing the constants of this enum type, in the order they're declared. This method may be used to iterate over the constants. |
