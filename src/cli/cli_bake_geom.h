#ifndef AUTO_REMESHER_CLI_BAKE_GEOM_H
#define AUTO_REMESHER_CLI_BAKE_GEOM_H

#include "cli_bake_extra.h"
#include "cli_gltf_scene.h"
#include "cli_options.h"

#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>

#include <set>
#include <string>
#include <vector>

namespace cli {

int bakeGeometricChannelsForMesh(const Options& options,
    const GltfScene& scene,
    const BakeMeshInput& mesh,
    const BakeTargets& targets,
    const std::vector<int>& remeshedMaterials,
    const std::set<int>& materials,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::vector<AutoRemesher::Vector3>& normals,
    const std::string& sidecarBase,
    BakeProduct* product,
    unsigned long long* sidecarOnlyPixels,
    std::set<int>* coveredEmbeddedMaterials);

} // namespace cli

#endif // AUTO_REMESHER_CLI_BAKE_GEOM_H
