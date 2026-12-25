// Copyright © 2023-2026 Cory Petkovsek, Roope Palmroos, and Contributors.

// Compiles the parts of meshoptimizer we use, with the functions renamed by this header
#define CLUSTERLOD_IMPLEMENTATION
#include "terrain_3d_meshopt.h"

#include "thirdparty/meshoptimizer/allocator.cpp"
#include "thirdparty/meshoptimizer/clusterizer.cpp"
#include "thirdparty/meshoptimizer/indexgenerator.cpp"
#include "thirdparty/meshoptimizer/meshletutils.cpp"
#include "thirdparty/meshoptimizer/partition.cpp"
#include "thirdparty/meshoptimizer/simplifier.cpp"
#include "thirdparty/meshoptimizer/spatialorder.cpp"
