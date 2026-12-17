# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)
- android: `Engine.Builder.pipelineCacheFile(String)` keeps the Vulkan pipeline cache in a file
  across runs; `Engine.getPipelineCacheFileStats()` and `Engine.isPipelineCacheUnsaved()` report
  on it. The Vulkan backend reports the cache's load and unsaved state through
  `Platform::debugUpdateStat` when `backend.vulkan.enable_pipeline_cache_persistence` is on.