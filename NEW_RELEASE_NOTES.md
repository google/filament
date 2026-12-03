# Filament Release Notes log

**If you are merging a PR into main**: please add the release note below, under the *Release notes

**If you are cherry-picking a commit into an rc/ branch**: add the release note under the
appropriate header in [RELEASE_NOTES.md](./RELEASE_NOTES.md).

## Release notes for next branch cut
- filagui: fix `ImGuiHelper` drawing nothing with Dear ImGui 1.92.9, which no longer updates the
  obsolete `ImDrawData::CmdListsCount` in `ImGui::Render()`
- resgen, bluegl: generated ELF assembly and the BlueGL Linux trampolines now carry a
  `.note.GNU-stack` section, so linking Filament's static libraries with GNU ld no longer marks
  the output as needing an executable stack
- gltfio: `AssetLoader::destroyAsset()` now destroys each instance root's transform component
  directly rather than relying on `Engine` garbage collection (#10852)
- filamentapp: `HeadlessDisplayManager` now waits before retrying a declined frame, so headless
  runs are no longer dominated by retries of skipped frames
- engine: `Renderer::skipFrame()` takes a new `Renderer::SkipFrameHint` (`IDLE`, `SPURIOUS`,
  `DISPLAY_STUFFED` or `RECLAIM_MEMORY`) that tells Filament why the frame is skipped, so it can
  keep transient caches warm, defer amortized asynchronous work, or free transient memory
  immediately. The hint is also available in Java and JavaScript.
