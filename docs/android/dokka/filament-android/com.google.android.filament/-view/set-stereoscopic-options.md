//[filament-android](../../../index.md)/[com.google.android.filament](../index.md)/[View](index.md)/[setStereoscopicOptions](set-stereoscopic-options.md)

# setStereoscopicOptions

[main]\
open fun [setStereoscopicOptions](set-stereoscopic-options.md)(options: [View.StereoscopicOptions](-stereoscopic-options/index.md))

Sets the stereoscopic rendering options for this view. 

Stereoscopic rendering uses multiview, rendering each eye into a separate layer of a layered render target.

Currently, the following features are not supported with stereoscopic rendering:

- post-processing
- shadowing
- punctual lights Stereo rendering depends on device and platform support. To check if stereo rendering is supported, use Engine::isStereoSupported(). If stereo rendering is not supported, then the stereoscopic options have no effect.

#### Parameters

main

| | |
|---|---|
| options | The stereoscopic options to use on this view |
