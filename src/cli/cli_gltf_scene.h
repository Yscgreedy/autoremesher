/*
 * AutoRemesher headless CLI - glTF 2.0 scene containers.
 *
 * The CLI reads the whole container once and treats the pipeline as an in-place
 * patch of one mesh inside it, so a rigged .glb keeps the nodes, skins, animations
 * and materials it came with instead of being exploded into .obj plus a skin map:
 *
 *   loadGlbScene()   GLB (or a .gltf with data: buffers) -> GltfScene
 *   writeGltfScene() remeshed faces -> same document, target mesh replaced
 *
 * What is preserved verbatim: scenes, nodes and their TRS/matrix, skins with
 * inverseBindMatrices and skeleton, animations, materials, textures, images,
 * samplers, extensions, and every bufferView/accessor the pipeline does not
 * touch.  Only the target mesh's primitives (and its extras.AR_quads block)
 * are rewritten.
 */
#ifndef AUTO_REMESHER_CLI_GLTF_SCENE_H
#define AUTO_REMESHER_CLI_GLTF_SCENE_H

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "cli_json.h"

namespace cli {

struct ExportFileError;

// One mesh node in the document.  M8 remeshes the largest one; M12 walks the
// whole list and splits the quad budget between them.
struct GltfMeshTarget {
    size_t mesh = 0;
    int node = -1;
    size_t triangleCount = 0;
};

struct GltfMorphTarget {
    std::vector<AutoRemesher::Vector3> positionDeltas;
    std::vector<AutoRemesher::Vector3> normalDeltas;
    // TANGENT delta, xyz only.  glTF stores a morph TANGENT as VEC4 because the
    // base channel needs the handedness in w, but a delta is a change in
    // direction: adding two handedness signs is meaningless, so w is inherited
    // from the base TANGENT and only the direction moves.  Empty when the target
    // carries no TANGENT.
    std::vector<AutoRemesher::Vector3> tangentDeltas;
};

// One generic per-vertex attribute carried through the remesh.  glTF reserves
// "_"-prefixed attribute names for application data ("_MASK", "_AO"), and a
// float VEC1..VEC4 is the only shape this pipeline can interpolate: an integer
// or normalized accessor would have to be re-quantized on a mesh whose vertices
// do not exist yet, so those stay in the document untouched.
struct GltfCustomAttribute {
    std::string name;
    size_t components = 1;
    // components per source vertex, in the same order as scene.vertices.
    std::vector<float> values;
};

struct GltfScene {
    JsonValue json;
    std::vector<uint8_t> bin;
    std::string sourcePath;

    // Mesh nodes of the default scene, in document order.
    std::vector<GltfMeshTarget> targets;
    // Which target the import block below describes.
    size_t selected = 0;

    // Imported geometry: triangles index `vertices`; `faceUvs` is per triangle
    // corner (three entries per triangle) when the source carried TEXCOORD_0.
    std::vector<AutoRemesher::Vector3> vertices;
    std::vector<std::vector<size_t>> triangles;
    std::vector<AutoRemesher::Vector3> normals;
    std::vector<std::vector<AutoRemesher::Vector2>> faceUvs;
    std::vector<int> faceMaterialIds;
    std::vector<std::string> materialNames;

    AutoRemesher::SkinningData skinning;
    bool hasSkinning = false;
    // Local skin joint index -> node index; empty when the target has no skin.
    std::vector<int> skinJointNodes;
    int skinIndex = -1;

    // Optional per-vertex COLOR_0 (normalized RGBA) and primitive.targets[].
    std::vector<std::array<float, 4>> vertexColors;
    size_t vertexColorComponents = 0;
    std::vector<GltfMorphTarget> morphTargets;
    // Optional per-vertex TEXCOORD_1 - the Lightmap/Detail channel an engine
    // binds through material.occlusionTexture.texCoord = 1.  One entry per
    // imported vertex, so a primitive without the attribute contributes (0,0)
    // instead of shifting the array against scene.vertices.
    std::vector<std::array<float, 2>> vertexUvs1;
    // "_"-prefixed float attributes, one block per name, each sized to
    // scene.vertices.  Empty when the source carries none.
    std::vector<GltfCustomAttribute> customAttributes;

    bool fromGlb = false;
    // BIN byte counts before and after quantization/compression (#99).
    size_t binBytesRaw = 0;
    size_t binBytesFinal = 0;
    size_t quantizeSavedBytes = 0;
};

// The remeshed result for one target.  Pointers are borrowed for the call.
struct GltfMeshOutput {
    void bindSkinFrom(const AutoRemesher::AutoRemesher& remesher);

    const std::vector<AutoRemesher::Vector3>* vertices = nullptr;
    const std::vector<std::vector<size_t>>* faces = nullptr;
    const std::vector<AutoRemesher::Vector2>* vertexUvs = nullptr;
    const std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs = nullptr;
    const std::vector<AutoRemesher::Vector3>* normals = nullptr;
    // Per-face-corner normals (#100): when set and aligned with the faces, the
    // weld keys each corner on its own normal, so a hard edge splits glTF
    // vertices exactly as it splits the OBJ corner vn indices.
    const std::vector<std::vector<AutoRemesher::Vector3>>* faceCornerNormals = nullptr;
    // Per face material index in the document's materials array; empty means
    // every face is unassigned (-1).
    const std::vector<int>* faceMaterialIds = nullptr;
    const std::vector<std::string>* materialNames = nullptr;
    const std::vector<int>* faceGroupIds = nullptr;
    const std::vector<std::string>* groupNames = nullptr;
    // Optional per-vertex attributes (M9 skin, M10 tangent).
    const std::vector<std::array<int, 4>>* joints = nullptr;
    const std::vector<std::array<double, 4>>* weights = nullptr;
    // Influences five to eight (#105).  Both null unless the run asked for eight
    // and the transfer produced a second set; written as JOINTS_1/WEIGHTS_1 on
    // every primitive whose JOINTS_0/WEIGHTS_0 is written, because glTF reads the
    // two sets as one skin and a primitive with only the first set would drop
    // the influences the caller paid for.
    const std::vector<std::array<int, 4>>* joints2 = nullptr;
    const std::vector<std::array<double, 4>>* weights2 = nullptr;
    // Per-vertex TEXCOORD_1 (#105): the migrated Lightmap UV channel.
    const std::vector<std::array<float, 2>>* vertexUvs1 = nullptr;
    // "_"-prefixed float attributes carried through the same barycentric map.
    const std::vector<GltfCustomAttribute>* customAttributes = nullptr;
    // Per-vertex TANGENT (xyzw), used when faceTangents is absent.
    const std::vector<std::array<double, 4>>* tangents = nullptr;
    // Per-face-corner TANGENT, matching faceUvs' shape.  Preferred: a UV seam
    // has two frames at one vertex, which a per-vertex channel cannot express.
    const std::vector<std::vector<std::array<double, 4>>>* faceTangents = nullptr;
    // Baked material textures to embed: one PNG per material slot.  Written as
    // bufferView -> image -> texture and bound to the material's baseColorTexture.
    struct BakedTexture {
        int material = -1;
        int width = 0;
        int height = 0;
        // "baseColor", "normal", "occlusion", "emissive", "metallicRoughness",
        // "occlusionMetallicRoughness", or "thickness".
        std::string channel = "baseColor";
        double thicknessFactor = 0.0;
        std::vector<uint8_t> png;
    };
    const std::vector<BakedTexture>* bakedTextures = nullptr;
    // "corner", "vertex", "hybrid" or "none": decides which UV channel
    // wins when both are present, exactly like the OBJ writer.
    std::string uvMode = "none";
    // Optional transferred COLOR_0 and Morph Targets (M13).
    const std::vector<std::array<float, 4>>* vertexColors = nullptr;
    size_t vertexColorComponents = 0;
    const std::vector<GltfMorphTarget>* morphTargets = nullptr;
    // Optional glTF export quantization / compression switches (#99).
    bool gltfQuantize = false;
    std::string gltfCompress = "none";
    size_t* uvChartGroupCount = nullptr;
};

// True for a GLB container (magic) or a .gltf/.glb name.  A .gltf is JSON plus
// either a base64 data: buffer or an external .bin; the DOCUMENT path is the
// same, so the caller only needs to know "this is a glTF scene, not an OBJ".
bool isGltfPath(std::string_view path);

const JsonValue* materialVariantMappings(const JsonValue& primitive);

// Read a whole scene.  On success `targets` lists every mesh node and the
// import block describes the largest one.
bool loadGlbScene(const std::string& path, GltfScene* scene, std::string* error);

// Import one target of an already loaded scene into the geometry block.  Used by
// the multi-mesh path, which remeshes every node in turn and patches its own
// mesh; loadGlbScene() only imports the largest one.
bool importGltfMesh(GltfScene* scene, size_t targetIndex, std::string* error);

void populateGltfBoneDirections(const JsonValue& document,
    const std::vector<int>& skinJointNodes,
    AutoRemesher::SkinningData* skinning);

// Start from an empty document: one scene, one node, one empty mesh.  Used when
// the input was OBJ and the caller asked for a GLB output.
void makeEmptyGltfScene(GltfScene* scene);

// Materialise one target's remeshed faces into scene->json, append the new
// accessors/bufferViews to the BIN chunk, and write the GLB atomically.
// transferGltfVertexAttributes() - the COLOR_0 / morph target / TEXCOORD_1 /
// custom attribute migration - lives in cli_gltf_attributes.h, which is where a
// reader of the barycentric map should look; this header only carries the
// containers it fills.
bool writeGltfScene(const std::string& path, GltfScene* scene, const GltfMeshOutput& mesh, std::string* error,
    std::string* uvMode = nullptr, size_t* writtenUvs = nullptr, ExportFileError* fileError = nullptr);

// Read a written GLB back as polygons: POSITION, the AR_quads face list and
// per-corner TEXCOORD_0.  This is how the report's exported topology and UV
// blocks are measured when the output itself is a .glb (the OBJ path reads the
// OBJ back instead).
bool readGlbMeshPolygons(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* faces,
    std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs,
    std::string* error);

} // namespace cli

#endif
