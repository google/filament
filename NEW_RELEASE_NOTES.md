# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- android: add `AutomationEngine.destroy(Engine, Scene)` to free native resources on the Engine
  thread; `AutomationEngine.getColorGrading(Engine)` is now `@Nullable` (returns `null` until
  color grading settings first differ from defaults) [⚠️ **API Change**]
