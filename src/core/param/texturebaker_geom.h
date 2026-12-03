#ifndef AUTO_REMESHER_TEXTUREBAKER_GEOM_H
#define AUTO_REMESHER_TEXTUREBAKER_GEOM_H

#include <AutoRemesher/TextureBaker>

namespace AutoRemesher {

// Evaluates any combination of GeometricAo, BentNormal, Curvature, and Thickness
// in a single rasterization + high-poly BVH pass.
GeometricBakeResult bakeGeometricMapsImpl(
    const TextureBakeInput& input,
    const TextureBakeOptions& options,
    const GeometricBakeRequest& request);

} // namespace AutoRemesher

#endif
