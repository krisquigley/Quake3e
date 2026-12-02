# renderer2 (not built)

This is the OpenGL2 renderer inherited from ioquake3. It is no longer built: the Makefile, CMake and the MSVC solutions do not include it, and `cl_renderer` only offers `opengl` and `vulkan`.

It was dropped from the build because it no longer compiled on main, and nothing used it. The OpenGL (`code/renderer`) and Vulkan (`code/renderervk`) renderers share their frontend in `code/renderercommon`, and this renderer was never part of that work.

The source is kept only as a reference for the Vulkan renderer's physically based materials and shadow mapping (see `tr_glsl.c`, `glsl/lightall_*.glsl`, `glsl/shadowfill_*`, `glsl/pshadow_*` and the cube map and sun shadow code). Once the Vulkan renderer has PBR materials and shadows, this directory will be deleted.
