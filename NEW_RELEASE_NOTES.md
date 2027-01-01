# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- materials: fix uninitialized clear coat parameters in screen-space reflections of anisotropic
  materials [**Recompile Materials to take effect**]
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)
- vulkan: reduce the CPU cost of calling Vulkan device functions. BlueVK functions are shared by the
  whole process and now change when a `VkDevice` is bound or unbound. Don't call them from another
  thread while creating or destroying an `Engine`, unless all the `Engine`s share the same Vulkan
  context. To use them with your own `VkDevice` while an `Engine` exists, call
  `bluevk::bindDevice()`
- vulkan: resizing a window no longer waits for the queue to be idle, and
  `VulkanPlatform::hasResized()` no longer queries the surface capabilities every frame
