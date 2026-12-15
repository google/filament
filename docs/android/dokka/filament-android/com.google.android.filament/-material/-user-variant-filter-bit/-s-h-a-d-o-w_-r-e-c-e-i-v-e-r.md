//[filament-android](../../../../index.md)/[com.google.android.filament](../../index.md)/[Material](../index.md)/[UserVariantFilterBit](index.md)/[SHADOW_RECEIVER](-s-h-a-d-o-w_-r-e-c-e-i-v-e-r.md)

# SHADOW_RECEIVER

[main]\
val [SHADOW_RECEIVER](-s-h-a-d-o-w_-r-e-c-e-i-v-e-r.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 4

Shadow receiver 

Filtering this bit removes the shadow receiving code from offline compiled materials (.filamat), so the material never receives shadows. It also prevents shadow receiver specializations from being compiled at runtime.
