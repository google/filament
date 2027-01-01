# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- vulkan: key `VulkanPipelineCache` by a monotonic `VulkanProgram` ID instead of raw `VkShaderModule`
  handles so destroyed-material handle reuse cannot bind a stale pipeline (#10786)
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)