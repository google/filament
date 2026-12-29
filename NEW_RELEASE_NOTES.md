# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- gltfio: Android's `ResourceLoader` now decodes WebP textures with the platform's decoder when gltfio
  is built without libwebp, which is the default (#10969)
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)