# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)
- backend: `VulkanPlatform::ImageSyncData` has a new optional field, `backendSemaphore`, that
  implementations of `VulkanPlatform::acquire()` can use instead of managing their own semaphores.
  This changes the size of the struct, so subclasses of `VulkanPlatform` must be recompiled. The
  backend now also waits on `imageReadySemaphore`, if set, when `acquire()` returns
  `VK_SUBOPTIMAL_KHR`
