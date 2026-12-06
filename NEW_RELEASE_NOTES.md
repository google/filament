# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- filamat: completely remove the SRE variant bit [⚠️ **New Material Version**]
- engine: align `View`'s `BufferPoolAllocator` to `alignof(PerRenderableData)` (16 bytes), fixing
  misaligned `PerRenderableData` staging buffers on platforms where `alignof(std::max_align_t)` is
  8 (such as 32-bit Android x86 and Apple ARM64) (#10922)
- engine: remove instanced stereoscopic rendering. Multiview is now the only stereo mode and the
  matc default. `StereoscopicType::INSTANCED` is deprecated, and the engine treats it as `NONE`
  with a warning. Metal no longer supports stereo. [⚠️ **Recompile Materials**]
