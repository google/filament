//[filament-android](../../../../index.md)/[com.google.android.filament](../../index.md)/[Material](../index.md)/[UserVariantFilterBit](index.md)

# UserVariantFilterBit

[main]\
open class [UserVariantFilterBit](index.md)

## Properties

| Name | Summary |
|---|---|
| [ALL](-a-l-l.md) | [main]<br>val [ALL](-a-l-l.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 511 |
| [DIRECTIONAL_LIGHTING](-d-i-r-e-c-t-i-o-n-a-l_-l-i-g-h-t-i-n-g.md) | [main]<br>val [DIRECTIONAL_LIGHTING](-d-i-r-e-c-t-i-o-n-a-l_-l-i-g-h-t-i-n-g.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 1<br>Directional lighting Since directional lighting was migrated to specialization constants, filtering this bit no longer affects the size of offline compiled materials (.filamat). |
| [DYNAMIC_LIGHTING](-d-y-n-a-m-i-c_-l-i-g-h-t-i-n-g.md) | [main]<br>val [DYNAMIC_LIGHTING](-d-y-n-a-m-i-c_-l-i-g-h-t-i-n-g.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 2<br>Dynamic lighting Since dynamic lighting was migrated to specialization constants, filtering this bit no longer affects the size of offline compiled materials (.filamat). |
| [FOG](-f-o-g.md) | [main]<br>val [FOG](-f-o-g.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 16<br>Fog Filtering this bit removes the fog code (and its sampler) from offline compiled materials (.filamat). |
| [MOTION_VECTORS](-m-o-t-i-o-n_-v-e-c-t-o-r-s.md) | [main]<br>val [MOTION_VECTORS](-m-o-t-i-o-n_-v-e-c-t-o-r-s.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 256<br>Motion vectors |
| [SHADOW_RECEIVER](-s-h-a-d-o-w_-r-e-c-e-i-v-e-r.md) | [main]<br>val [SHADOW_RECEIVER](-s-h-a-d-o-w_-r-e-c-e-i-v-e-r.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 4<br>Shadow receiver Filtering this bit removes the shadow receiving code from offline compiled materials (.filamat), so the material never receives shadows. |
| [SKINNING](-s-k-i-n-n-i-n-g.md) | [main]<br>val [SKINNING](-s-k-i-n-n-i-n-g.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 8<br>Skinning |
| [SSR](-s-s-r.md) | [main]<br>val [SSR](-s-s-r.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 64<br>Screen-space reflections |
| [STE](-s-t-e.md) | [main]<br>val [STE](-s-t-e.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 128<br>Stereo rendering |
| [VSM](-v-s-m.md) | [main]<br>val [VSM](-v-s-m.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 32<br>Variance shadow maps |
