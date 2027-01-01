# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- vulkan: add optional `VulkanPlatform::tryAcquire()` virtual hook for non-blocking swapchain
  acquisition (source-compatible; binary subclasses of `VulkanPlatform` must rebuild, and
  subclasses wrapping `VulkanPlatform::acquire()` should handle `VK_TIMEOUT`/`VK_NOT_READY` or
  override `tryAcquire()`)
- vulkan: defer initial layout transitions on newly created textures; binding an uninitialized
  texture to a descriptor set inside an active render pass now triggers a precondition failure
  (create/upload or bind the texture before `beginRenderPass()`)
- materials: fix uninitialized clear coat parameters in screen-space reflections of anisotropic
  materials [**Recompile Materials to take effect**]
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)