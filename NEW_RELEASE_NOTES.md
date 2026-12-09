# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- filamat: convert SRE (shadow receiver) variant into a specialization constant. [⚠️ **Recompile Materials**]
- materials: `variantFilter: [vsm]` now keeps the color pass shaders. In `VSM`, `DPCF` and `PCSS`
  views these materials are drawn without received shadows instead of failing with a missing
  variant
- engine: `Renderer::skipFrame()` takes a new `Renderer::SkipFrameHint` (`IDLE`, `SPURIOUS`,
  `DISPLAY_STUFFED` or `RECLAIM_MEMORY`) that tells Filament why the frame is skipped, so it can
  keep transient caches warm, defer amortized asynchronous work, or free transient memory
  immediately. The hint is also available in Java and JavaScript.
- filamat: renumber the SPIR-V IDs of Vulkan shaders densely, which makes Vulkan materials about
  15% smaller [**Recompile Materials to take effect**]
