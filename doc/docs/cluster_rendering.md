Cluster Rendering
=================

This page explains how the experimental cluster renderer works inside. To use it, read [Cluster LODs](instancer.md#cluster-lods) instead.

It borrows its main ideas from Unreal Engine's Nanite. A normal LOD replaces a whole object at once. Here a mesh is split into small clusters of triangles, and the GPU picks the level of detail for each cluster of each instance. The near side of a large rock can have full detail, while its far side has much less.

## Building Clusters

[Terrain3DClusterMesh](../doc_classes/Terrain3DClusterMesh.xml) builds the clusters from LOD0, using [meshoptimizer](https://github.com/zeux/meshoptimizer).

1. The mesh is split into clusters of up to 128 triangles. This is level 0, with the original triangles.
2. Neighboring clusters are gathered into groups. Each group is simplified as one piece to about half its triangles, then split into new clusters. These are the next level.
3. This repeats until one cluster is left, or the mesh can't be simplified any further.

While a group is simplified, the vertices it shares with other groups are locked, so its border always matches its neighbors. The next level is grouped differently, so edges that were locked get simplified later. Vertices where two surfaces meet are always locked.

Simplifying only removes vertices, so all levels share one vertex list.

## Picking Clusters

Each group stores the error of its simplified version, which is how far the surface may have moved. The error never gets smaller at higher levels.

The error allowed for a group depends on its distance from the camera, so that it stays below about `cluster_error` pixels on screen. A cluster is drawn if both of these are true:

* The simplified version of its own group is not good enough.
* The simplified version of the group it was made from is good enough, or it has the original triangles.

This draws each part of the mesh exactly once. All clusters in a group use the same numbers, so they switch together. As the borders of groups match, there are no cracks between levels.

A compute shader checks this for every cluster of every instance, every frame.

## Drawing

Each surface has one MultiMesh, in which every instance is one cluster instead of one object. The compute shader writes the picked clusters straight into its buffer, and their number into its indirect draw command. The CPU doesn't need to know what was picked.

The MultiMesh uses a mesh of 128 empty triangles. The vertex shader reads the real vertices from textures. This is why a material can't be used directly. Terrain3D writes a shader that matches the StandardMaterial3D or ORMMaterial3D, and doesn't use clusters if the material has a feature it can't match.

Godot still does the rasterizing, lighting and shadows, so clusters work with its lights and environment settings.

If more clusters are needed than there is space for, they are picked again with less detail so there are no holes. The space is then increased over the next frames.

## Skipping Hidden Clusters

Clusters outside of the camera's view are skipped. Those hidden behind other opaque objects are found in two steps:

1. Before the frame is drawn, clusters are tested against the depth of the last frame. Hidden ones are set aside.
2. After the opaque objects of this frame are drawn, a compositor effect tests those clusters again with the new depth. Any that have come into view are drawn in the same frame, along with transparent objects.

So clusters don't appear a frame late, even if the camera moves quickly. For fast tests, the depth is reduced to a pyramid of smaller and smaller sizes, where each value is the furthest depth in the area it covers.

## Shadows

Shadows have their own MultiMesh and their own list of clusters, as something the camera can't see may still cast a shadow. This list isn't culled. Shadows of directional lights are simplified to what the shadow map can show. Instances within reach of other lights keep more detail.

## Differences from Nanite

* Triangles are drawn by the GPU's normal rasterizer. Nanite has its own for very small triangles.
* All clusters of a mesh stay in memory. They aren't compressed or streamed from disk.
* Every cluster of every instance is tested. Nanite skips many at once with a hierarchy.
* Clusters aren't saved by the instancer. They are built in the background after loading.
* Only one camera is supported. With more, the normal LODs are drawn.

## Exploring It

Run `res://tests/cluster_view.tscn` to see the clusters, groups, and levels of a mesh in different colors.

The code is in `src/terrain_3d_cluster_*`:

| File | Purpose |
|------|---------|
| `terrain_3d_cluster_mesh` | Builds and stores the clusters. Can also pick them on the CPU, for testing |
| `terrain_3d_cluster_renderer` | Uploads the data, runs the compute shaders, and owns the MultiMeshes |
| `terrain_3d_cluster_culler` | Tests for hidden clusters, with a compositor effect |
| `terrain_3d_cluster_material` | Writes shaders that match standard materials |
| `terrain_3d_cluster_gpu` | Compiles the compute shaders, and has shared helpers |

The scripting API is described in [Terrain3DClusterMesh](../doc_classes/Terrain3DClusterMesh.xml) and [Terrain3DClusterRenderer](../doc_classes/Terrain3DClusterRenderer.xml), and in the editor help.

The compute shaders are in `src/shaders/cluster_*.glsl`. Start with `cluster_select.glsl`, which picks the clusters.
