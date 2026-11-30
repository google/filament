//[filament-android](../../../../../index.md)/[com.google.android.filament](../../../index.md)/[View](../../index.md)/[TemporalAntiAliasingOptions](../index.md)/[JitterPattern](index.md)

# JitterPattern

[main]\
enum [JitterPattern](index.md)

## Entries

| | |
|---|---|
| [RGSS_X4](-r-g-s-s_-x4/index.md) | [main]<br>[RGSS_X4](-r-g-s-s_-x4/index.md)<br>4-samples, rotated grid sampling |
| [UNIFORM_HELIX_X4](-u-n-i-f-o-r-m_-h-e-l-i-x_-x4/index.md) | [main]<br>[UNIFORM_HELIX_X4](-u-n-i-f-o-r-m_-h-e-l-i-x_-x4/index.md)<br>4-samples, uniform grid in helix sequence |
| [HALTON_23_X8](-h-a-l-t-o-n_23_-x8/index.md) | [main]<br>[HALTON_23_X8](-h-a-l-t-o-n_23_-x8/index.md)<br>8-samples of halton 2,3 |
| [HALTON_23_X16](-h-a-l-t-o-n_23_-x16/index.md) | [main]<br>[HALTON_23_X16](-h-a-l-t-o-n_23_-x16/index.md)<br>16-samples of halton 2,3 |
| [HALTON_23_X32](-h-a-l-t-o-n_23_-x32/index.md) | [main]<br>[HALTON_23_X32](-h-a-l-t-o-n_23_-x32/index.md)<br>32-samples of halton 2,3 |
| [HALTON_23_SCALED](-h-a-l-t-o-n_23_-s-c-a-l-e-d/index.md) | [main]<br>[HALTON_23_SCALED](-h-a-l-t-o-n_23_-s-c-a-l-e-d/index.md)<br>Halton 2,3 scaled by upscaling^2 in [8, 128] samples |

## Functions

| Name | Summary |
|---|---|
| [toFilamentNative](to-filament-native.md) | [main]<br>open fun [toFilamentNative](to-filament-native.md)(): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) |
| [valueOf](value-of.md) | [main]<br>open fun [valueOf](value-of.md)(name: [String](https://developer.android.com/reference/kotlin/java/lang/String.html)): [View.TemporalAntiAliasingOptions.JitterPattern](index.md)<br>Returns the enum constant of this type with the specified name. The string must match exactly an identifier used to declare an enum constant in this type. (Extraneous whitespace characters are not permitted.) |
| [values](values.md) | [main]<br>open fun [values](values.md)(): [Array](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-array/index.html)&lt;[View.TemporalAntiAliasingOptions.JitterPattern](index.md)&gt;<br>Returns an array containing the constants of this enum type, in the order they're declared. This method may be used to iterate over the constants. |
