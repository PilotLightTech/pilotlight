# Pilot Light TODO

## Next
- [ ] Sandbox: editor vs. main camera

## Known Bugs
- [ ] Shadows: investigate column artifacts during cascade transitions.

## Improvements
- [ ] Renderer: lazily load shaders
- [x] Shader Library: spirv caches & hash system
- [ ] Renderer: level of detail support
- [ ] Renderer: probe schedules
- [ ] Renderer: cloud formations & high level clouds
- [ ] Renderer: transparency sorting
- [ ] Renderer: shadow update priorities
- [ ] Renderer: better culling system
- [ ] Renderer: reduce diffuse probe light leaking
- [x] Renderer: [ocean clipmap](water_clipmap.md)
- [ ] Terrain: morphing
- [ ] Terrain: fast temporary terrain
- [ ] Draw: local merging
- [ ] Draw: expose custom rects in font atlas for icons
- [ ] Texture: finish assets
- [ ] Texture: move ops from resource
- [ ] Asset: version checking
- [ ] Json (lib): integrate fixes from extension
- [ ] Core: fix api registry issues
- [ ] Dialog: finish dialogs
- [ ] Gizmo: make more independent
- [ ] ECS: re-add humanoid component
- [ ] padding penalties

## Future
- [ ] Core: streamlined command line app usage
- [ ] Build: command line args to build specific target
- [ ] Graphics: explore a WebGPU backend
- [ ] Graphics: explore a DirectX 12 backend
- [ ] Graphics: explore a indirect buffers
- [ ] Shader: precompiled assets
- [ ] Draw: font asset
- [ ] Draw: multiviewport
- [ ] Renderer: investigate GPU instance culling
- [ ] Renderer: morphing
- [ ] Renderer: transient resource system
- [ ] Renderer: supersampling
- [ ] Renderer: virtual textures
- [ ] Renderer: animation retargeting
- [ ] Renderer: video decoding (H264)
- [ ] Renderer: texture streaming
- [ ] Renderer: parallax occlusion
- [ ] Renderer: planar reflections
- [ ] Renderer: interactive water
- [ ] Renderer: motion blur
- [ ] Renderer: lens flare
- [ ] Renderer: volumetric fog
- [ ] Renderer: animated texturing
- [ ] Renderer: bokeh depth of field
- [ ] Renderer: chromatic aberration
- [ ] Renderer: light shafts
- [ ] Renderer: CPU particles
- [ ] Renderer: GPU particles
- [ ] Renderer: hair partical system
- [ ] Renderer: temporal antialiasing
- [ ] Renderer: stochastic screen space reflections
- [ ] Renderer: color grading
- [ ] Renderer: eye adaption
- [ ] Renderer: imposter system
- [ ] Renderer: foliage sytem
- [ ] Renderer: sharpen filter
- [ ] Renderer: occlusion culling with GPU queries
- [ ] Renderer: voxel global illumination
- [ ] Renderer: surfel global illumination
- [ ] Renderer: refraction caustics
- [ ] Renderer: refractions (screen space, blurred)
- [ ] Renderer: dynamic diffuse global illumination (DDGI)
- [ ] Renderer: translucent colored shadows
- [ ] Renderer: variable rate shading
- [ ] Renderer: ray tracing, path tracing (on GPU)
- [ ] Renderer: real time ray tracing: ambient occlusion, shadows, reflections
- [ ] Renderer: smooth particle hydrodynamics (SPH) fluid simulation
- [ ] Renderer: stochastic alphatest transparency
- [ ] Renderer: procedural terrain generator
- [ ] Renderer: forward only options
- [ ] Renderer: vertex painting
- [ ] Physics: broad phase passes
- [ ] Input: controller (rawinput, xinput), touch
- [ ] Input: controller feedback (vibration, LED)
- [ ] New Extension: custom image read/write
- [ ] New Extension: low level audio extension
- [ ] New Extension: generic event system
- [ ] New Extension: "any" system

## Design Questions
- [ ] Graphics: should we abstract memcpy for dynamic buffers (for eventual WebGPU support)?
- [ ] Renderer: should planetary coordinates be a core assumption or optional?
- [ ] Renderer: clustered forward lighting vs. current deferred/forward hybrid?
- [ ] Renderer: should we move to visibility buffers?
- [ ] World: double-precision positions and camera-relative rendering?

## Miscellaneous
- [ ] review whether image ops and texture extension should be merged
- [ ] review work needed to properly move texture ops from resource ext. to new texture extension