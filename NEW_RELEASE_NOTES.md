# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- vulkan: on the proprietary PowerVR driver before DDK 25.2, queries of one fence are serialized,
  so two threads polling it no longer make the driver close its sync fd twice (an fdsan abort on
  Android)
