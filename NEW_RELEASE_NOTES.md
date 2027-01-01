# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- materials: fix uninitialized clear coat parameters in screen-space reflections of anisotropic
  materials [**Recompile Materials to take effect**]
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)
- engine: `Engine::Builder::blobFunc()` sets the blob cache functions of the Platform the Engine
  creates
- android: `Engine.Builder.blobCache(BlobCache)` lets apps provide a blob cache, e.g. for OpenGL
  program binaries or the Vulkan pipeline cache
