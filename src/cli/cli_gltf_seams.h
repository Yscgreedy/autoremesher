#ifndef AR_CLI_GLTF_SEAMS_H
#define AR_CLI_GLTF_SEAMS_H

#include <cstddef>

namespace cli {

struct GltfScene;

// Check the raw geometry of the selected mesh only. This does not weld the scene.
[[nodiscard]] bool hasPossibleGltfAttributeSeams(const GltfScene& scene, size_t boundaryEdges);

} // namespace cli

#endif
