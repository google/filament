# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)
- vulkan: add the `backend.vulkan.enable_protected_memory` feature flag (enabled by default);
  setting it to `false` through `Engine::Builder::feature()` disables Vulkan protected memory
  device features, protected queue creation, and `VK_EXT_pipeline_protected_access` for
  applications that do not render protected content