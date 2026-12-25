# meshoptimizer

Unmodified files from https://github.com/zeux/meshoptimizer v1.3 (9e1f07b159d3cb777f1c67ed31fc11fd117986f4), MIT license.

Only the parts needed to build cluster LODs are included: `clusterlod.h` from `demo/`, and seven source files from `src/`.

Include it only through `src/terrain_3d_meshopt.h`, which renames its functions. Godot has its own copy of meshoptimizer, so a static build of Terrain3D would clash with it otherwise. `src/terrain_3d_meshopt.cpp` compiles the source files.

To update, copy the same files from a newer release, then add any new functions to the list in `terrain_3d_meshopt.h`.
