# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)
- vulkan: added `VulkanPlatform::Customization::swapChainImageCount` (defaulting to
  `minImageCount + 1`, or `minImageCount` if that is already 3 or more) and
  `VulkanPlatform::SwapChainBundle::{isReadable, isDepthTransient}` to support transient swapchain
  depth attachments and `SWAP_CHAIN_CONFIG_READABLE` depth readback; custom `VulkanPlatform`
  subclasses overriding `getSwapChainBundle()` that preserve or read swapchain depth after a pass
  must now set `isReadable = true`
