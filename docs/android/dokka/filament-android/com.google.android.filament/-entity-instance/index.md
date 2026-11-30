//[filament-android](../../../index.md)/[com.google.android.filament](../index.md)/[EntityInstance](index.md)

# EntityInstance

[main]\
@[Retention](https://developer.android.com/reference/kotlin/java/lang/annotation/Retention.html)(value = [CLASS](https://developer.android.com/reference/kotlin/java/lang/annotation/RetentionPolicy.html#CLASS))

@[Target](https://developer.android.com/reference/kotlin/java/lang/annotation/Target.html)(value = [])

annotation class [EntityInstance](index.md)

Represents an opaque handle to a component in a component manager. 

Instances are not stable when a component is added, removed or gc() is called on a component manager. Clients should store entities instead of instances, and query instances dynamically via `getInstance()`.

## Properties

| Name | Summary |
|---|---|
| [NULL](-n-u-l-l.md) | [main]<br>val [NULL](-n-u-l-l.md): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) = 0 |

## Functions

| Name | Summary |
|---|---|
| [annotationType](../../com.google.android.filament.proguard/-used-by-reflection/index.md#-2087345088%2FFunctions%2F-214843558) | [main]<br>abstract fun [annotationType](../../com.google.android.filament.proguard/-used-by-reflection/index.md#-2087345088%2FFunctions%2F-214843558)(): [Class](https://developer.android.com/reference/kotlin/java/lang/Class.html)&lt;out [Annotation](https://developer.android.com/reference/kotlin/java/lang/annotation/Annotation.html)&gt; |
| [equals](../../com.google.android.filament.proguard/-used-by-reflection/index.md#-1297283241%2FFunctions%2F-214843558) | [main]<br>abstract fun [equals](../../com.google.android.filament.proguard/-used-by-reflection/index.md#-1297283241%2FFunctions%2F-214843558)(p: [Any](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-any/index.html)): [Boolean](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-boolean/index.html) |
| [hashCode](../../com.google.android.filament.proguard/-used-by-reflection/index.md#-867487634%2FFunctions%2F-214843558) | [main]<br>abstract fun [hashCode](../../com.google.android.filament.proguard/-used-by-reflection/index.md#-867487634%2FFunctions%2F-214843558)(): [Int](https://kotlinlang.org/api/latest/jvm/stdlib/kotlin-stdlib/kotlin/-int/index.html) |
| [toString](../../com.google.android.filament.proguard/-used-by-reflection/index.md#-1045653699%2FFunctions%2F-214843558) | [main]<br>abstract fun [toString](../../com.google.android.filament.proguard/-used-by-reflection/index.md#-1045653699%2FFunctions%2F-214843558)(): [String](https://developer.android.com/reference/kotlin/java/lang/String.html) |
