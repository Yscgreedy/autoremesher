/*
 * AutoRemesher headless CLI - weld and GPU-order pass of the glTF writer.
 *
 * The exporter turns a quad mesh into glTF primitives in two steps: weld the
 * per-corner streams into one vertex list, then permute that list into the order
 * a GPU reads it best.  Both passes only reshuffle data the caller already
 * produced, and both are large enough that keeping them inside
 * cli_gltf_export.cpp pushed that file against the 1500-line budget.  They live
 * here with their own header so the writer can stay a writer.
 *
 * One name per vertex record: the weld key carries the vertex id, the material
 * slot, and the quantised normal/uv/tangent, because two corners of one vertex
 * are different glTF vertices when they meet at a UV seam or a hard edge.
 */
#ifndef AUTO_REMESHER_CLI_GLTF_WELD_H
#define AUTO_REMESHER_CLI_GLTF_WELD_H

#include "cli_gltf_scene.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace cli {

// Everything one welded mesh carries, in the flattened layout the accessors use:
// component-interleaved float streams, one entry per welded vertex for the index
// streams, and one bucket of triangles per material slot.
struct GltfWeldResult {
    std::vector<float> positions;
    std::vector<float> normals;
    std::vector<float> uvs;
    std::vector<float> uvs1;
    std::vector<float> tangents;
    std::vector<uint16_t> joints;
    std::vector<float> weights;
    std::vector<uint16_t> joints2;
    std::vector<float> weights2;
    std::vector<float> colors;
    size_t colorComponents = 0;
    // One component-interleaved stream per custom attribute, in the order the
    // caller supplied them so the names and the values keep their pairing.
    std::vector<std::vector<float>> customValues;
    std::vector<std::vector<float>> morphPositions;
    std::vector<std::vector<float>> morphNormals;
    std::vector<std::vector<float>> morphTangents;
    std::vector<uint32_t> faceSizes;
    std::vector<uint32_t> faceCorners;
    std::map<int, std::vector<uint32_t>> indicesByMaterial;
    size_t uniqueVertices = 0;
    bool wroteUv = false;
    bool wroteCornerUv = false;
    bool wroteVertexUv = false;
};

// Weld one remeshed mesh.  Fails when the arrays are null/empty or a face corner
// names a vertex outside the list; every optional channel is simply absent from
// the result when it is absent from the input, which is what keeps a default run
// byte-identical to the historical writer.
bool gltfWeldMesh(const GltfMeshOutput& mesh, GltfWeldResult* result, std::string* error);

// meshoptimizer's cache and fetch passes, applied to the welded result.  Both
// only permute; the AR_quads corner list and the triangle buckets move with the
// vertices so the polygon block still names the same positions.
void gltfReorderIndices(GltfWeldResult* weld);
void gltfReorderVertices(GltfWeldResult* weld);

} // namespace cli

#endif
