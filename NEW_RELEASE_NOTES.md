# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- filamat: convert SRE (shadow receiver) variant into a specialization constant. [⚠️ **Recompile Materials**]
- filamat: completely remove the SRE variant bit [⚠️ **New Material Version**]
- materials: `variantFilter: [vsm]` now keeps the color pass shaders. In `VSM`, `DPCF` and `PCSS`
  views these materials are drawn without received shadows instead of failing with a missing
  variant
