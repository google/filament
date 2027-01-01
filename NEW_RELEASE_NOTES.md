# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- materials: fix uninitialized clear coat parameters in screen-space reflections of anisotropic
  materials [**Recompile Materials to take effect**]
- android: the Filament AARs no longer require apps to compile against API 37 (`minCompileSdk` is
  now 21 in their AAR metadata) (#10929)
- vulkan: color grading is now a subpass of the color pass when MSAA, TAA, bloom and depth of field
  are all disabled, which can reduce the bandwidth and memory usage of tile-based GPUs. With FXAA
  or dynamic resolution, this also needs a color buffer without padding (i.e. no guard band, and
  dimensions that are multiples of 16)
- materials: fix the descriptor of subpass inputs on Vulkan. Materials that use `subpasses` (and
  `framebufferFetch`) fail to load on Vulkan until they are recompiled
  [**Recompile Materials to take effect**]
