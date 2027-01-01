# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- materials: fix uninitialized clear coat parameters in screen-space reflections of anisotropic
  materials [**Recompile Materials to take effect**]
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)
- vulkan: auto-resolved MSAA color sidecars now use `VK_ATTACHMENT_STORE_OP_DONT_CARE` (and
  `VK_ATTACHMENT_LOAD_OP_DONT_CARE` when not cleared) on all GPUs, not only those with lazily
  allocated memory. Rendering multiple `View`s into a single `samples > 1` `RenderTarget` backed by
  a 1x texture no longer preserves earlier `View`s on desktop Vulkan, matching OpenGL, Metal, and
  mobile Vulkan; attach a multisampled texture to accumulate across passes or `View`s.
