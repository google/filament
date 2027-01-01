# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- materials: fix uninitialized clear coat parameters in screen-space reflections of anisotropic
  materials [**Recompile Materials to take effect**]
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)
- vulkan: add a `VulkanPlatform::createVkImageFromExternal()` overload that takes the metadata of
  the image, which is now the one that the backend calls. By default it calls the existing one, so
  custom platforms keep working, including those that derive from `VulkanPlatformAndroid`. They must
  be recompiled, since this adds a virtual function.
- vulkan: custom platforms don't need to provide the staging buffer of software decoded YUV images
  anymore (`stagingBuffer`, `stagingMemory`, and `stagingBufferSize` of
  `VulkanPlatform::ImageData::Bundle` are deprecated).
- vulkan: software decoded YUV external images that are not streamed are now only uploaded once. To
  display new contents, use a stream or call `Texture::setExternalImage()` again.
