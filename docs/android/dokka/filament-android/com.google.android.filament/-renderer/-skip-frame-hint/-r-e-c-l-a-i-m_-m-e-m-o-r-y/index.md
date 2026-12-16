//[filament-android](../../../../../index.md)/[com.google.android.filament](../../../index.md)/[Renderer](../../index.md)/[SkipFrameHint](../index.md)/[RECLAIM_MEMORY](index.md)

# RECLAIM_MEMORY

[main]\
[RECLAIM_MEMORY](index.md)

The client is stopping rendering and wants unused transient caches (such as FrameGraph textures and staging buffers) evicted immediately without blocking. 

Because command execution is asynchronous and in-flight GPU frames retain references to transient resources until completion, a single non-blocking call may not free resources used by frames still executing on the GPU. To synchronously reclaim all transient memory before returning (for example, when pausing rendering or handling a system memory trim callback), drain the GPU before and after calling skipFrame():

```kotlin

engine.flushAndWait(); // wait for in-flight GPU work to finish
renderer.skipFrame(0, Renderer.SkipFrameHint.RECLAIM_MEMORY); // queue cache eviction
engine.flushAndWait(); // wait for eviction to complete

```
