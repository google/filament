# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- vulkan: gate swapchain `VK_IMAGE_USAGE_TRANSFER_SRC_BIT` on `SWAP_CHAIN_CONFIG_READABLE` (and
  mask against `VkSurfaceCapabilitiesKHR::supportedUsageFlags`), handle `VK_SUBOPTIMAL_KHR`
  acquires without recreate/frame-drop loops when surface extent is unchanged, extend
  `VulkanPlatform::SwapChainBundle` with `preTransform` and `colorUsage` (changes struct size;
  external `VulkanPlatform` subclasses must be rebuilt), and add opt-in
  `backend.vulkan.enable_swapchain_pre_transform` support for pre-rotated swapchains (note: when
  enabled, `beginFrame()` synchronizes the main thread with `makeCurrent()`'s acquire to avoid
  stale post-rotation frames, reducing main/backend overlap during acquire; profile on target
  Android hardware before enabling by default). Clients calling `readPixels()` or `copyFrame()`
  from a Vulkan surface swapchain must pass `SwapChain::CONFIG_READABLE` as documented.
- materials: fix uninitialized clear coat parameters in screen-space reflections of anisotropic
  materials [**Recompile Materials to take effect**]
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)