#include "cli_gltf_scene.h"

#include "cli_gltf_accessor.h"
#include "cli_gltf_compress.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>

#ifndef AR_VERSION
#define AR_VERSION "1.4.0"
#endif
#ifndef AR_GIT_DESCRIBE
#define AR_GIT_DESCRIBE "unknown"
#endif

namespace cli {

namespace {

    const uint32_t kGlbMagic = 0x46546C67u;
    const uint32_t kJsonChunk = 0x4E4F534Au;
    const uint32_t kBinChunk = 0x004E4942u;
    const int kModeTriangles = 4;

    bool readWholeFile(const std::string& path, std::vector<uint8_t>* out, std::string* error)
    {
        std::ifstream stream(path, std::ios::binary);
        if (!stream) {
            *error = "failed to open " + path;
            return false;
        }
        out->assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        if (out->empty()) {
            *error = "empty file: " + path;
            return false;
        }
        return true;
    }

    bool decodeBase64(std::string_view text, std::vector<uint8_t>* out)
    {
        static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        int values[256];
        for (int i = 0; i < 256; ++i)
            values[i] = -1;
        for (int i = 0; i < 64; ++i)
            values[static_cast<unsigned char>(alphabet[i])] = i;
        out->clear();
        int accumulator = 0;
        int bits = 0;
        for (const char c : text) {
            if (c == '=')
                break;
            const int value = values[static_cast<unsigned char>(c)];
            if (value < 0)
                continue;
            accumulator = (accumulator << 6) | value;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out->push_back(static_cast<uint8_t>((accumulator >> bits) & 0xFF));
            }
        }
        return true;
    }

    bool parseGlbBytes(const std::vector<uint8_t>& bytes, JsonValue* json, std::vector<uint8_t>* bin, std::string* error)
    {
        if (bytes.size() < 20 || readLe32(bytes.data()) != kGlbMagic) {
            *error = "invalid GLB header";
            return false;
        }
        const uint32_t version = readLe32(bytes.data() + 4);
        if (version != 2) {
            *error = "GLB version " + std::to_string(version) + " is not glTF 2.0";
            return false;
        }
        const uint32_t totalLength = readLe32(bytes.data() + 8);
        const size_t limit = std::min<size_t>(bytes.size(), totalLength);
        size_t offset = 12;
        std::string jsonText;
        while (offset + 8 <= limit) {
            const uint32_t length = readLe32(bytes.data() + offset);
            const uint32_t type = readLe32(bytes.data() + offset + 4);
            offset += 8;
            if (offset + length > limit) {
                *error = "GLB chunk runs past the end of the file";
                return false;
            }
            if (type == kJsonChunk) {
                jsonText.assign(reinterpret_cast<const char*>(bytes.data() + offset), length);
                while (!jsonText.empty() && (jsonText.back() == ' ' || jsonText.back() == '\0'))
                    jsonText.pop_back();
            } else if (type == kBinChunk) {
                bin->assign(bytes.begin() + offset, bytes.begin() + offset + length);
            }
            offset += length;
        }
        if (jsonText.empty()) {
            *error = "GLB has no JSON chunk";
            return false;
        }
        return parseJson(jsonText, json, error);
    }

    bool bufferBytesFromUri(std::string_view uri, std::vector<uint8_t>* out, std::string* error)
    {
        if (!uri.starts_with("data:")) {
            *error = "external buffer URIs are not supported; save the asset as .glb (" + std::string(uri) + ")";
            return false;
        }
        const size_t marker = uri.find(";base64,");
        if (marker == std::string_view::npos) {
            *error = "only base64 data: URIs are supported for .gltf buffers";
            return false;
        }
        return decodeBase64(uri.substr(marker + 8), out);
    }

    // Concatenate every buffer into one BIN chunk and re-base every bufferView
    // on it.  GLB already is one buffer; a .gltf may spread data over several
    // URIs, and the exporter only ever appends to buffer 0.
    bool normalizeBuffers(JsonValue* json, std::vector<uint8_t>* bin, std::string* error)
    {
        JsonValue* buffers = json->find("buffers");
        if (nullptr == buffers || !buffers->isArray()) {
            *error = "glTF has no buffers array";
            return false;
        }
        std::vector<size_t> bases(buffers->size(), 0);
        std::vector<uint8_t> combined;
        for (size_t i = 0; i < buffers->size(); ++i) {
            const JsonValue& buffer = buffers->at(i);
            bases[i] = combined.size();
            const JsonValue* uri = buffer.find("uri");
            if (nullptr != uri && uri->isString()) {
                std::vector<uint8_t> bytes;
                if (!bufferBytesFromUri(uri->text, &bytes, error))
                    return false;
                combined.insert(combined.end(), bytes.begin(), bytes.end());
            } else if (i == 0 && !bin->empty()) {
                combined.insert(combined.end(), bin->begin(), bin->end());
            }
            while (combined.size() % 4 != 0)
                combined.push_back(0);
        }
        JsonValue* views = json->find("bufferViews");
        if (nullptr != views && views->isArray()) {
            for (size_t i = 0; i < views->size(); ++i) {
                JsonValue& view = views->at(i);
                JsonValue* bufferIndex = view.find("buffer");
                const long long which = nullptr != bufferIndex ? bufferIndex->asInt(0) : 0;
                if (which < 0 || static_cast<size_t>(which) >= bases.size()) {
                    *error = "bufferView " + std::to_string(i) + " names a buffer that does not exist";
                    return false;
                }
                const long long offset = nullptr != view.find("byteOffset") ? view.find("byteOffset")->asInt(0) : 0;
                if (offset < 0) {
                    *error = "bufferView " + std::to_string(i) + " has a negative byteOffset";
                    return false;
                }
                const size_t bufferBase = bases[static_cast<size_t>(which)];
                // A meshopt view's byteOffset/Length describe the decoded buffer,
                // and decodeMeshoptBufferViews() re-bases it right after this
                // call, so it is allowed to lie past the still-compressed BIN.
                const JsonValue* extensions = view.find("extensions");
                const bool meshopt = nullptr != extensions && extensions->isObject()
                    && nullptr != extensions->find("EXT_meshopt_compression");
                if (static_cast<uint64_t>(offset) > static_cast<uint64_t>(std::numeric_limits<long long>::max()) - static_cast<uint64_t>(bufferBase)
                    || (!meshopt && static_cast<uint64_t>(offset) > static_cast<uint64_t>(combined.size()) - static_cast<uint64_t>(bufferBase))) {
                    *error = "bufferView " + std::to_string(i) + " byteOffset runs past buffer";
                    return false;
                }
                view.set("buffer", JsonValue::makeInt(0));
                view.set("byteOffset", JsonValue::makeInt(static_cast<long long>(bufferBase) + offset));
            }
        }
        JsonValue normalized = JsonValue::makeArray();
        normalized.push(JsonValue::makeObject());
        normalized.at(0).set("byteLength", JsonValue::makeInt(static_cast<long long>(combined.size())));
        json->set("buffers", std::move(normalized));
        *bin = std::move(combined);
        return true;
    }

    struct Matrix4 {
        double m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    };

    Matrix4 multiply(const Matrix4& a, const Matrix4& b)
    {
        Matrix4 result;
        for (int column = 0; column < 4; ++column) {
            for (int row = 0; row < 4; ++row) {
                double value = 0.0;
                for (int k = 0; k < 4; ++k)
                    value += a.m[k * 4 + row] * b.m[column * 4 + k];
                result.m[column * 4 + row] = value;
            }
        }
        return result;
    }

    std::vector<double> numbersOf(const JsonValue* array)
    {
        std::vector<double> out;
        if (nullptr == array || !array->isArray())
            return out;
        out.reserve(array->size());
        for (size_t i = 0; i < array->size(); ++i)
            out.push_back(array->at(i).asNumber(0.0));
        return out;
    }

    Matrix4 localTransform(const JsonValue& node)
    {
        Matrix4 result;
        const JsonValue* matrix = node.find("matrix");
        if (nullptr != matrix && matrix->isArray() && matrix->size() == 16) {
            for (size_t i = 0; i < 16; ++i)
                result.m[i] = matrix->at(i).asNumber(0.0);
            return result;
        }
        const std::vector<double> translation = numbersOf(node.find("translation"));
        const std::vector<double> rotation = numbersOf(node.find("rotation"));
        const std::vector<double> scale = numbersOf(node.find("scale"));
        const double tx = translation.size() == 3 ? translation[0] : 0.0;
        const double ty = translation.size() == 3 ? translation[1] : 0.0;
        const double tz = translation.size() == 3 ? translation[2] : 0.0;
        const double sx = scale.size() == 3 ? scale[0] : 1.0;
        const double sy = scale.size() == 3 ? scale[1] : 1.0;
        const double sz = scale.size() == 3 ? scale[2] : 1.0;
        double x = 0.0, y = 0.0, z = 0.0, w = 1.0;
        if (rotation.size() == 4) {
            x = rotation[0];
            y = rotation[1];
            z = rotation[2];
            w = rotation[3];
        }
        const double xx = x * x, yy = y * y, zz = z * z;
        const double xy = x * y, xz = x * z, yz = y * z;
        const double wx = w * x, wy = w * y, wz = w * z;
        const double r00 = 1.0 - 2.0 * (yy + zz);
        const double r01 = 2.0 * (xy - wz);
        const double r02 = 2.0 * (xz + wy);
        const double r10 = 2.0 * (xy + wz);
        const double r11 = 1.0 - 2.0 * (xx + zz);
        const double r12 = 2.0 * (yz - wx);
        const double r20 = 2.0 * (xz - wy);
        const double r21 = 2.0 * (yz + wx);
        const double r22 = 1.0 - 2.0 * (xx + yy);
        // Column-major: m[0..3] is the first column of T * R * S.
        result.m[0] = r00 * sx;
        result.m[1] = r10 * sx;
        result.m[2] = r20 * sx;
        result.m[3] = 0.0;
        result.m[4] = r01 * sy;
        result.m[5] = r11 * sy;
        result.m[6] = r21 * sy;
        result.m[7] = 0.0;
        result.m[8] = r02 * sz;
        result.m[9] = r12 * sz;
        result.m[10] = r22 * sz;
        result.m[11] = 0.0;
        result.m[12] = tx;
        result.m[13] = ty;
        result.m[14] = tz;
        result.m[15] = 1.0;
        return result;
    }

    void sceneRoots(const JsonValue& document, std::vector<int>* roots)
    {
        const JsonValue* scenes = document.find("scenes");
        const JsonValue* sceneIndex = document.find("scene");
        if (nullptr != scenes && scenes->isArray() && scenes->size() > 0) {
            const JsonValue* sceneNodes = nullptr;
            if (nullptr != sceneIndex && sceneIndex->isNumber() && static_cast<size_t>(sceneIndex->asInt()) < scenes->size())
                sceneNodes = scenes->at(static_cast<size_t>(sceneIndex->asInt())).find("nodes");
            if (nullptr == sceneNodes)
                sceneNodes = scenes->at(0).find("nodes");
            const std::vector<double> values = numbersOf(sceneNodes);
            for (const double value : values)
                roots->push_back(static_cast<int>(value));
            if (!roots->empty())
                return;
        }
        const JsonValue* nodes = document.find("nodes");
        if (nullptr == nodes || !nodes->isArray())
            return;
        std::set<int> children;
        for (size_t i = 0; i < nodes->size(); ++i) {
            for (const double child : numbersOf(nodes->at(i).find("children")))
                children.insert(static_cast<int>(child));
        }
        for (size_t i = 0; i < nodes->size(); ++i) {
            if (!children.contains(static_cast<int>(i)))
                roots->push_back(static_cast<int>(i));
        }
    }

    // World transform per node and the parent link, both in node-index space.
    void computeWorld(const JsonValue& document, std::vector<Matrix4>* world, std::vector<int>* parents)
    {
        const JsonValue* nodes = document.find("nodes");
        const size_t count = (nullptr != nodes && nodes->isArray()) ? nodes->size() : 0;
        world->assign(count, Matrix4());
        parents->assign(count, -1);
        std::vector<int> roots;
        sceneRoots(document, &roots);
        std::vector<char> seen(count, 0);
        std::vector<std::pair<int, Matrix4>> stack;
        for (const int root : roots) {
            if (root < 0 || static_cast<size_t>(root) >= count)
                continue;
            stack.push_back({ root, Matrix4() });
        }
        while (!stack.empty()) {
            const int index = stack.back().first;
            const Matrix4 parentWorld = stack.back().second;
            stack.pop_back();
            if (index < 0 || static_cast<size_t>(index) >= count || seen[static_cast<size_t>(index)])
                continue;
            seen[static_cast<size_t>(index)] = 1;
            (*world)[static_cast<size_t>(index)] = multiply(parentWorld, localTransform(nodes->at(static_cast<size_t>(index))));
            const std::vector<double> children = numbersOf(nodes->at(static_cast<size_t>(index)).find("children"));
            for (const double child : children) {
                const int childIndex = static_cast<int>(child);
                if (childIndex < 0 || static_cast<size_t>(childIndex) >= count || seen[static_cast<size_t>(childIndex)])
                    continue;
                (*parents)[static_cast<size_t>(childIndex)] = index;
                stack.push_back({ childIndex, (*world)[static_cast<size_t>(index)] });
            }
        }
        // Sweep any orphan node hierarchies not referenced by scenes[0].nodes
        // (e.g. a skeleton root left outside the default scene's root list).
        std::vector<char> hasParentNode(count, 0);
        for (size_t i = 0; i < count; ++i) {
            for (const double child : numbersOf(nodes->at(i).find("children"))) {
                const int childIndex = static_cast<int>(child);
                if (childIndex >= 0 && static_cast<size_t>(childIndex) < count)
                    hasParentNode[static_cast<size_t>(childIndex)] = 1;
            }
        }
        for (size_t i = 0; i < count; ++i) {
            if (seen[i] || hasParentNode[i])
                continue;
            stack.push_back({ static_cast<int>(i), Matrix4() });
            while (!stack.empty()) {
                const int index = stack.back().first;
                const Matrix4 parentWorld = stack.back().second;
                stack.pop_back();
                if (index < 0 || static_cast<size_t>(index) >= count || seen[static_cast<size_t>(index)])
                    continue;
                seen[static_cast<size_t>(index)] = 1;
                (*world)[static_cast<size_t>(index)] = multiply(parentWorld, localTransform(nodes->at(static_cast<size_t>(index))));
                const std::vector<double> children = numbersOf(nodes->at(static_cast<size_t>(index)).find("children"));
                for (const double child : children) {
                    const int childIndex = static_cast<int>(child);
                    if (childIndex < 0 || static_cast<size_t>(childIndex) >= count || seen[static_cast<size_t>(childIndex)])
                        continue;
                    (*parents)[static_cast<size_t>(childIndex)] = index;
                    stack.push_back({ childIndex, (*world)[static_cast<size_t>(index)] });
                }
            }
        }
    }

    size_t primitiveTriangleCount(const JsonValue& document, const std::vector<uint8_t>& bin, const JsonValue& primitive)
    {
        const JsonValue* mode = primitive.find("mode");
        if (nullptr != mode && mode->asInt(kModeTriangles) != kModeTriangles)
            return 0;
        const JsonValue* attributes = primitive.find("attributes");
        const JsonValue* position = nullptr != attributes ? attributes->find("POSITION") : nullptr;
        if (nullptr == position)
            return 0;
        AccessorView view;
        std::string error;
        if (!resolveAccessor(document, bin, static_cast<int>(position->asInt(-1)), &view, &error))
            return 0;
        const JsonValue* indices = primitive.find("indices");
        if (nullptr != indices && indices->isNumber()) {
            AccessorView indexView;
            if (resolveAccessor(document, bin, static_cast<int>(indices->asInt(-1)), &indexView, &error))
                return indexView.count / 3;
        }
        return view.count / 3;
    }

    size_t meshTriangleCount(const JsonValue& document, const std::vector<uint8_t>& bin, size_t meshIndex)
    {
        const JsonValue* meshes = document.find("meshes");
        if (nullptr == meshes || !meshes->isArray() || meshIndex >= meshes->size())
            return 0;
        const JsonValue* primitives = meshes->at(meshIndex).find("primitives");
        if (nullptr == primitives || !primitives->isArray())
            return 0;
        size_t total = 0;
        for (size_t i = 0; i < primitives->size(); ++i)
            total += primitiveTriangleCount(document, bin, primitives->at(i));
        return total;
    }

    std::string materialNameAt(const JsonValue& document, size_t index)
    {
        const JsonValue* materials = document.find("materials");
        if (nullptr != materials && materials->isArray() && index < materials->size()) {
            const JsonValue* name = materials->at(index).find("name");
            if (nullptr != name && name->isString() && !name->text.empty())
                return name->text;
        }
        return "material_" + std::to_string(index);
    }

    void buildMaterialNames(const JsonValue& document, GltfScene* scene)
    {
        scene->materialNames.clear();
        const JsonValue* materials = document.find("materials");
        if (nullptr == materials || !materials->isArray())
            return;
        for (size_t i = 0; i < materials->size(); ++i)
            scene->materialNames.push_back(materialNameAt(document, i));
    }

    void buildBoneDirections(const JsonValue& document,
        const std::vector<Matrix4>& world,
        const std::vector<int>& parents,
        const std::vector<int>& skinJointNodes,
        AutoRemesher::SkinningData* skinning)
    {
        if (nullptr == skinning || skinJointNodes.empty())
            return;
        const JsonValue* nodes = document.find("nodes");
        skinning->boneDirections.assign(skinJointNodes.size(), AutoRemesher::Vector3(0, 1, 0));
        skinning->jointNames.assign(skinJointNodes.size(), std::string());
        skinning->jointPositions.assign(skinJointNodes.size(), AutoRemesher::Vector3(0, 0, 0));
        if (nullptr == nodes || !nodes->isArray())
            return;

        std::vector<char> isSkinJoint(nodes->size(), 0);
        for (const int joint : skinJointNodes) {
            if (joint >= 0 && static_cast<size_t>(joint) < nodes->size())
                isSkinJoint[static_cast<size_t>(joint)] = 1;
        }

        for (size_t k = 0; k < skinJointNodes.size(); ++k) {
            const int joint = skinJointNodes[k];
            if (joint < 0 || static_cast<size_t>(joint) >= nodes->size())
                continue;
            const Matrix4& jointWorld = world[static_cast<size_t>(joint)];
            const AutoRemesher::Vector3 position(jointWorld.m[12], jointWorld.m[13], jointWorld.m[14]);
            skinning->jointPositions[k] = position;
            const JsonValue* name = nodes->at(static_cast<size_t>(joint)).find("name");
            if (nullptr != name && name->isString())
                skinning->jointNames[k] = name->text;

            AutoRemesher::Vector3 parentDir(0, 0, 0);
            bool hasParentDir = false;
            int ancestor = (static_cast<size_t>(joint) < parents.size()) ? parents[static_cast<size_t>(joint)] : -1;
            for (size_t steps = 0; ancestor >= 0 && static_cast<size_t>(ancestor) < world.size() && steps < nodes->size(); ++steps) {
                const Matrix4& ancestorWorld = world[static_cast<size_t>(ancestor)];
                const AutoRemesher::Vector3 delta(
                    position.x() - ancestorWorld.m[12],
                    position.y() - ancestorWorld.m[13],
                    position.z() - ancestorWorld.m[14]);
                if (delta.lengthSquared() > 1e-12) {
                    parentDir = delta.normalized();
                    hasParentDir = true;
                    break;
                }
                ancestor = (static_cast<size_t>(ancestor) < parents.size()) ? parents[static_cast<size_t>(ancestor)] : -1;
            }

            std::vector<AutoRemesher::Vector3> tier1Skin;
            std::vector<AutoRemesher::Vector3> tier2NonMesh;
            std::vector<AutoRemesher::Vector3> tier3Other;
            const std::vector<double> children = numbersOf(nodes->at(static_cast<size_t>(joint)).find("children"));
            for (const double child : children) {
                const int childIndex = static_cast<int>(child);
                if (childIndex < 0 || static_cast<size_t>(childIndex) >= world.size())
                    continue;
                const Matrix4& childWorld = world[static_cast<size_t>(childIndex)];
                const AutoRemesher::Vector3 delta(
                    childWorld.m[12] - position.x(),
                    childWorld.m[13] - position.y(),
                    childWorld.m[14] - position.z());
                if (delta.lengthSquared() <= 1e-12)
                    continue;
                const AutoRemesher::Vector3 unit = delta.normalized();
                if (isSkinJoint[static_cast<size_t>(childIndex)])
                    tier1Skin.push_back(unit);
                else if (nullptr == nodes->at(static_cast<size_t>(childIndex)).find("mesh"))
                    tier2NonMesh.push_back(unit);
                else
                    tier3Other.push_back(unit);
            }

            const std::vector<AutoRemesher::Vector3>* chosenDirs = &tier3Other;
            if (!tier1Skin.empty())
                chosenDirs = &tier1Skin;
            else if (!tier2NonMesh.empty())
                chosenDirs = &tier2NonMesh;

            if (chosenDirs->size() == 1) {
                skinning->boneDirections[k] = (*chosenDirs)[0];
            } else if (chosenDirs->size() >= 2) {
                AutoRemesher::Vector3 sum(0, 0, 0);
                for (const auto& d : *chosenDirs)
                    sum += d;
                const double r = sum.length() / static_cast<double>(chosenDirs->size());
                if (r >= 0.15)
                    skinning->boneDirections[k] = sum.normalized();
                else if (hasParentDir)
                    skinning->boneDirections[k] = parentDir;
                else if (sum.lengthSquared() > 1e-12)
                    skinning->boneDirections[k] = sum.normalized();
            } else if (hasParentDir) {
                skinning->boneDirections[k] = parentDir;
            }
        }
    }

    // "_"-prefixed attributes are application data (glTF reserves the leading
    // underscore for it).  Only FLOAT with 1-4 components is carried: the map
    // this pipeline applies is a weighted sum, and a normalized byte would have
    // to be re-quantized against a mesh whose vertices do not exist yet.
    bool readCustomAttribute(const JsonValue& document, const std::vector<uint8_t>& bin,
        const std::string& name, const JsonValue& accessorValue, size_t vertexCount,
        GltfCustomAttribute* out)
    {
        AccessorView view;
        std::string ignored;
        if (!accessorValue.isNumber()
            || !resolveAccessor(document, bin, static_cast<int>(accessorValue.asInt(-1)), &view, &ignored))
            return false;
        if (view.componentType != 5126 || view.components < 1 || view.components > 4)
            return false;
        std::vector<float> values;
        if (!readAccessorFloat(document, bin, static_cast<int>(accessorValue.asInt(-1)),
                view.components, &values, &ignored))
            return false;
        if (values.size() != vertexCount * view.components)
            return false;
        out->name = name;
        out->components = view.components;
        out->values = std::move(values);
        return true;
    }

    bool importPrimitive(const JsonValue& document, const std::vector<uint8_t>& bin,
        const JsonValue& primitive, const std::vector<int>& jointNodes,
        size_t morphTargetCount,
        GltfScene* scene, bool* haveUv, bool* haveUv1, bool* haveNormals, bool* haveSkin,
        bool* haveSkin2, std::string* error)
    {
        const JsonValue* mode = primitive.find("mode");
        if (nullptr != mode && mode->asInt(kModeTriangles) != kModeTriangles) {
            *error = "only TRIANGLES primitives are supported (mode " + std::to_string(mode->asInt()) + ")";
            return false;
        }
        const JsonValue* attributes = primitive.find("attributes");
        if (nullptr == attributes || !attributes->isObject()) {
            *error = "primitive has no attributes";
            return false;
        }
        const JsonValue* position = attributes->find("POSITION");
        if (nullptr == position) {
            *error = "primitive has no POSITION attribute";
            return false;
        }
        std::vector<float> positions;
        if (!readAccessorFloat(document, bin, static_cast<int>(position->asInt(-1)), 3, &positions, error))
            return false;
        const size_t vertexCount = positions.size() / 3;
        std::vector<uint32_t> indices;
        const JsonValue* indicesValue = primitive.find("indices");
        if (nullptr != indicesValue && indicesValue->isNumber()) {
            if (!readAccessorUint(document, bin, static_cast<int>(indicesValue->asInt(-1)), 1, &indices, error))
                return false;
        } else {
            indices.resize(vertexCount);
            for (size_t i = 0; i < vertexCount; ++i)
                indices[i] = static_cast<uint32_t>(i);
        }
        // Non-indexed primitives build their index list from the vertex count,
        // so a vertex count that is not a multiple of three would run the
        // triangle assembly below off the end of the list.  Checked after the
        // if/else so both forms are rejected before the loop.
        if (indices.size() % 3 != 0) {
            *error = "primitive index count is not a multiple of three";
            return false;
        }
        std::vector<float> normals;
        const JsonValue* normalValue = attributes->find("NORMAL");
        if (nullptr != normalValue && *haveNormals) {
            std::string normalError;
            if (!readAccessorFloat(document, bin, static_cast<int>(normalValue->asInt(-1)), 3, &normals, &normalError) || normals.size() != positions.size()) {
                normals.clear();
                *haveNormals = false;
            }
        } else {
            *haveNormals = false;
        }
        std::vector<float> uvs;
        const JsonValue* uvValue = attributes->find("TEXCOORD_0");
        if (nullptr != uvValue && *haveUv) {
            std::string uvError;
            if (!readAccessorFloat(document, bin, static_cast<int>(uvValue->asInt(-1)), 2, &uvs, &uvError) || uvs.size() != vertexCount * 2) {
                uvs.clear();
                *haveUv = false;
            }
        } else {
            *haveUv = false;
        }
        std::vector<uint32_t> joints;
        std::vector<float> weights;
        const JsonValue* jointsValue = attributes->find("JOINTS_0");
        const JsonValue* weightsValue = attributes->find("WEIGHTS_0");
        if (nullptr != jointsValue && nullptr != weightsValue && *haveSkin) {
            std::string skinError;
            if (!readAccessorUint(document, bin, static_cast<int>(jointsValue->asInt(-1)), 4, &joints, &skinError)
                || !readAccessorFloat(document, bin, static_cast<int>(weightsValue->asInt(-1)), 4, &weights, &skinError)
                || joints.size() != vertexCount * 4 || weights.size() != vertexCount * 4) {
                *haveSkin = false;
            }
        } else {
            *haveSkin = false;
        }
        // JOINTS_1/WEIGHTS_1 (#105).  All-or-nothing across the primitives of the
        // imported mesh, exactly like JOINTS_0: one primitive without the second
        // set would otherwise leave half the vertex list with an influence list
        // five bones long and half with four, and the writer has one decision to
        // make per primitive.
        std::vector<uint32_t> joints2;
        std::vector<float> weights2;
        const JsonValue* joints2Value = attributes->find("JOINTS_1");
        const JsonValue* weights2Value = attributes->find("WEIGHTS_1");
        if (nullptr != joints2Value && nullptr != weights2Value && *haveSkin && *haveSkin2) {
            std::string skinError;
            if (!readAccessorUint(document, bin, static_cast<int>(joints2Value->asInt(-1)), 4, &joints2, &skinError)
                || !readAccessorFloat(document, bin, static_cast<int>(weights2Value->asInt(-1)), 4, &weights2, &skinError)
                || joints2.size() != vertexCount * 4 || weights2.size() != vertexCount * 4) {
                *haveSkin2 = false;
            }
        } else {
            *haveSkin2 = false;
        }
        // TEXCOORD_1: the channel an engine binds through
        // material.occlusionTexture.texCoord = 1.  Read per vertex, like
        // TEXCOORD_0, so the migration can interpolate it with the same
        // barycentric map COLOR_0 uses.
        std::vector<float> uvs1;
        const JsonValue* uv1Value = attributes->find("TEXCOORD_1");
        if (nullptr != uv1Value && *haveUv1) {
            std::string uv1Error;
            if (!readAccessorFloat(document, bin, static_cast<int>(uv1Value->asInt(-1)), 2, &uvs1, &uv1Error)
                || uvs1.size() != vertexCount * 2) {
                uvs1.clear();
                *haveUv1 = false;
            }
        } else {
            *haveUv1 = false;
        }
        // "_"-prefixed float attributes of this primitive.  Collected before the
        // merge so a name only this primitive carries can be back-filled with
        // zeros for the vertices imported before it.
        std::vector<GltfCustomAttribute> primitiveAttributes;
        for (const auto& member : attributes->members) {
            if (member.first.size() < 2 || member.first[0] != '_')
                continue;
            GltfCustomAttribute attribute;
            if (readCustomAttribute(document, bin, member.first, member.second, vertexCount, &attribute))
                primitiveAttributes.push_back(std::move(attribute));
        }
        long long material = -1;
        const JsonValue* materialValue = primitive.find("material");
        if (nullptr != materialValue && materialValue->isNumber())
            material = materialValue->asInt(-1);
        std::vector<std::array<float, 4>> colors;
        size_t colorComponents = 0;
        const JsonValue* colorValue = attributes->find("COLOR_0");
        if (nullptr != colorValue && colorValue->isNumber()) {
            std::string colorError;
            if (!readColorAccessor(document, bin, static_cast<int>(colorValue->asInt(-1)), &colors, &colorComponents, &colorError)
                || colors.size() != vertexCount) {
                colors.clear();
                colorComponents = 0;
            }
        }
        const size_t base = scene->vertices.size();
        // TEXCOORD_1 lives in a parallel per-vertex array, so a primitive without
        // it contributes (0,0) instead of shifting every later vertex.  A
        // document that carries the channel on no primitive clears the array at
        // the end of importTarget, which is what keeps "absent" distinguishable
        // from "present and zero".
        if (!uvs1.empty()) {
            if (scene->vertexUvs1.size() < base)
                scene->vertexUvs1.resize(base, std::array<float, 2> { { 0.0f, 0.0f } });
            for (size_t i = 0; i < vertexCount; ++i)
                scene->vertexUvs1.push_back(std::array<float, 2> { { uvs1[i * 2], uvs1[i * 2 + 1] } });
        } else if (!scene->vertexUvs1.empty()) {
            scene->vertexUvs1.resize(base + vertexCount, std::array<float, 2> { { 0.0f, 0.0f } });
        }
        // Same alignment rule for the "_" attributes: every block ends this
        // primitive with exactly (base + vertexCount) entries, zeros where the
        // source had nothing.
        for (GltfCustomAttribute& existing : scene->customAttributes) {
            if (existing.values.size() < base * existing.components)
                existing.values.resize(base * existing.components, 0.0f);
        }
        for (GltfCustomAttribute& found : primitiveAttributes) {
            GltfCustomAttribute* known = nullptr;
            for (GltfCustomAttribute& existing : scene->customAttributes) {
                if (existing.name == found.name) {
                    known = &existing;
                    break;
                }
            }
            if (nullptr == known) {
                GltfCustomAttribute block;
                block.name = found.name;
                block.components = found.components;
                block.values.assign(base * found.components, 0.0f);
                block.values.insert(block.values.end(), found.values.begin(), found.values.end());
                scene->customAttributes.push_back(std::move(block));
            } else if (known->components == found.components) {
                known->values.insert(known->values.end(), found.values.begin(), found.values.end());
            }
        }
        for (GltfCustomAttribute& existing : scene->customAttributes) {
            const size_t wanted = (base + vertexCount) * existing.components;
            if (existing.values.size() < wanted)
                existing.values.resize(wanted, 0.0f);
        }
        for (size_t i = 0; i < vertexCount; ++i)
            scene->vertices.push_back(AutoRemesher::Vector3(positions[i * 3], positions[i * 3 + 1], positions[i * 3 + 2]));
        if (!colors.empty()) {
            if (scene->vertexColors.size() < base)
                scene->vertexColors.resize(base, std::array<float, 4> { { 1.0f, 1.0f, 1.0f, 1.0f } });
            scene->vertexColors.insert(scene->vertexColors.end(), colors.begin(), colors.end());
            scene->vertexColorComponents = std::max(scene->vertexColorComponents, colorComponents);
        } else if (!scene->vertexColors.empty()) {
            scene->vertexColors.resize(base + vertexCount, std::array<float, 4> { { 1.0f, 1.0f, 1.0f, 1.0f } });
        }
        if (morphTargetCount > 0) {
            const JsonValue* targetsValue = primitive.find("targets");
            for (size_t t = 0; t < morphTargetCount; ++t) {
                GltfMorphTarget& morph = scene->morphTargets[t];
                std::vector<float> deltaPos;
                std::vector<float> deltaNorm;
                std::vector<float> deltaTang;
                if (nullptr != targetsValue && targetsValue->isArray() && t < targetsValue->size()) {
                    const JsonValue& targetObj = targetsValue->at(t);
                    const JsonValue* posAcc = targetObj.find("POSITION");
                    if (nullptr != posAcc && posAcc->isNumber()) {
                        std::string morphError;
                        if (!readAccessorFloat(document, bin, static_cast<int>(posAcc->asInt(-1)), 3, &deltaPos, &morphError)
                            || deltaPos.size() != vertexCount * 3)
                            deltaPos.clear();
                    }
                    const JsonValue* normAcc = targetObj.find("NORMAL");
                    if (nullptr != normAcc && normAcc->isNumber()) {
                        std::string morphError;
                        if (!readAccessorFloat(document, bin, static_cast<int>(normAcc->asInt(-1)), 3, &deltaNorm, &morphError)
                            || deltaNorm.size() != vertexCount * 3)
                            deltaNorm.clear();
                    }
                    // A morph TANGENT is VEC4 on disk because the base channel's w
                    // is the handedness; the delta only moves the direction, so w is
                    // read past and the base TANGENT keeps its own sign.
                    const JsonValue* tangentAcc = targetObj.find("TANGENT");
                    if (nullptr != tangentAcc && tangentAcc->isNumber()) {
                        std::string morphError;
                        if (!readAccessorFloat(document, bin, static_cast<int>(tangentAcc->asInt(-1)), 4, &deltaTang, &morphError)
                            || deltaTang.size() != vertexCount * 4) {
                            deltaTang.clear();
                            if (!readAccessorFloat(document, bin, static_cast<int>(tangentAcc->asInt(-1)), 3, &deltaTang, &morphError)
                                || deltaTang.size() != vertexCount * 3)
                                deltaTang.clear();
                        }
                    }
                }
                if (!deltaPos.empty()) {
                    for (size_t i = 0; i < vertexCount; ++i)
                        morph.positionDeltas.push_back(AutoRemesher::Vector3(deltaPos[i * 3], deltaPos[i * 3 + 1], deltaPos[i * 3 + 2]));
                } else {
                    morph.positionDeltas.resize(base + vertexCount, AutoRemesher::Vector3(0.0, 0.0, 0.0));
                }
                if (!deltaNorm.empty()) {
                    if (morph.normalDeltas.size() < base)
                        morph.normalDeltas.resize(base, AutoRemesher::Vector3(0.0, 0.0, 0.0));
                    for (size_t i = 0; i < vertexCount; ++i)
                        morph.normalDeltas.push_back(AutoRemesher::Vector3(deltaNorm[i * 3], deltaNorm[i * 3 + 1], deltaNorm[i * 3 + 2]));
                } else if (!morph.normalDeltas.empty()) {
                    morph.normalDeltas.resize(base + vertexCount, AutoRemesher::Vector3(0.0, 0.0, 0.0));
                }
                if (!deltaTang.empty()) {
                    const size_t components = deltaTang.size() / vertexCount;
                    if (morph.tangentDeltas.size() < base)
                        morph.tangentDeltas.resize(base, AutoRemesher::Vector3(0.0, 0.0, 0.0));
                    for (size_t i = 0; i < vertexCount; ++i)
                        morph.tangentDeltas.push_back(AutoRemesher::Vector3(deltaTang[i * components],
                            deltaTang[i * components + 1], deltaTang[i * components + 2]));
                } else if (!morph.tangentDeltas.empty()) {
                    morph.tangentDeltas.resize(base + vertexCount, AutoRemesher::Vector3(0.0, 0.0, 0.0));
                }
            }
        }
        if (*haveNormals) {
            for (size_t i = 0; i < vertexCount; ++i)
                scene->normals.push_back(AutoRemesher::Vector3(normals[i * 3], normals[i * 3 + 1], normals[i * 3 + 2]));
        }
        if (*haveSkin) {
            const size_t oldSize = scene->skinning.vertexJoints.size();
            scene->skinning.vertexJoints.resize(oldSize + vertexCount);
            scene->skinning.vertexWeights.resize(oldSize + vertexCount);
            if (*haveSkin2) {
                scene->skinning.vertexJoints2.resize(oldSize + vertexCount);
                scene->skinning.vertexWeights2.resize(oldSize + vertexCount);
            }
            for (size_t i = 0; i < vertexCount; ++i) {
                std::array<int, 4> jointEntry { { -1, -1, -1, -1 } };
                std::array<double, 4> weightEntry { { 0.0, 0.0, 0.0, 0.0 } };
                for (int s = 0; s < 4; ++s) {
                    const uint32_t joint = joints[i * 4 + static_cast<size_t>(s)];
                    if (joint < jointNodes.size()) {
                        jointEntry[static_cast<size_t>(s)] = static_cast<int>(joint);
                        weightEntry[static_cast<size_t>(s)] = std::max(0.0, static_cast<double>(weights[i * 4 + static_cast<size_t>(s)]));
                    }
                }
                scene->skinning.vertexJoints[oldSize + i] = jointEntry;
                scene->skinning.vertexWeights[oldSize + i] = weightEntry;
                if (*haveSkin2) {
                    std::array<int, 4> jointEntry2 { { -1, -1, -1, -1 } };
                    std::array<double, 4> weightEntry2 { { 0.0, 0.0, 0.0, 0.0 } };
                    for (int s = 0; s < 4; ++s) {
                        const uint32_t joint = joints2[i * 4 + static_cast<size_t>(s)];
                        if (joint < jointNodes.size()) {
                            jointEntry2[static_cast<size_t>(s)] = static_cast<int>(joint);
                            weightEntry2[static_cast<size_t>(s)] = std::max(0.0, static_cast<double>(weights2[i * 4 + static_cast<size_t>(s)]));
                        }
                    }
                    scene->skinning.vertexJoints2[oldSize + i] = jointEntry2;
                    scene->skinning.vertexWeights2[oldSize + i] = weightEntry2;
                }
            }
        }
        for (size_t i = 0; i < indices.size(); i += 3) {
            const uint32_t a = indices[i];
            const uint32_t b = indices[i + 1];
            const uint32_t c = indices[i + 2];
            if (a >= vertexCount || b >= vertexCount || c >= vertexCount) {
                *error = "primitive index is outside its POSITION accessor";
                return false;
            }
            scene->triangles.push_back({ base + a, base + b, base + c });
            scene->faceMaterialIds.push_back(static_cast<int>(material));
            if (*haveUv) {
                std::vector<AutoRemesher::Vector2> corners;
                corners.push_back(AutoRemesher::Vector2(uvs[a * 2], uvs[a * 2 + 1]));
                corners.push_back(AutoRemesher::Vector2(uvs[b * 2], uvs[b * 2 + 1]));
                corners.push_back(AutoRemesher::Vector2(uvs[c * 2], uvs[c * 2 + 1]));
                scene->faceUvs.push_back(std::move(corners));
            }
        }
        return true;
    }

    bool importTarget(const JsonValue& document, const std::vector<uint8_t>& bin, const std::vector<Matrix4>& world, const std::vector<int>& parents, GltfScene* scene, std::string* error)
    {
        if (scene->targets.empty()) {
            *error = "the glTF scene has no mesh node";
            return false;
        }
        const GltfMeshTarget& target = scene->targets[scene->selected];
        const JsonValue* meshes = document.find("meshes");
        if (nullptr == meshes || !meshes->isArray() || target.mesh >= meshes->size()) {
            *error = "target mesh index is out of range";
            return false;
        }
        const JsonValue& mesh = meshes->at(target.mesh);
        const JsonValue* primitives = mesh.find("primitives");
        if (nullptr == primitives || !primitives->isArray() || primitives->size() == 0) {
            *error = "target mesh has no primitives";
            return false;
        }
        const JsonValue* nodes = document.find("nodes");
        if (nullptr == nodes || !nodes->isArray() || target.node < 0 || static_cast<size_t>(target.node) >= nodes->size()) {
            *error = "target node is out of range";
            return false;
        }
        const JsonValue& node = nodes->at(static_cast<size_t>(target.node));
        std::vector<int> jointNodes;
        int skinIndex = -1;
        const JsonValue* skinValue = node.find("skin");
        if (nullptr != skinValue && skinValue->isNumber()) {
            const JsonValue* skins = document.find("skins");
            if (nullptr != skins && skins->isArray() && static_cast<size_t>(skinValue->asInt()) < skins->size()) {
                skinIndex = static_cast<int>(skinValue->asInt());
                for (const double joint : numbersOf(skins->at(static_cast<size_t>(skinIndex)).find("joints")))
                    jointNodes.push_back(static_cast<int>(joint));
            }
        }
        scene->skinIndex = skinIndex;
        scene->skinJointNodes = jointNodes;
        bool haveUv = true;
        bool haveUv1 = true;
        bool haveNormals = true;
        bool haveSkin = skinIndex >= 0 && !jointNodes.empty();
        bool haveSkin2 = haveSkin;
        scene->vertexColors.clear();
        scene->vertexColorComponents = 0;
        scene->morphTargets.clear();
        scene->vertexUvs1.clear();
        scene->customAttributes.clear();
        size_t morphTargetCount = 0;
        for (size_t i = 0; i < primitives->size(); ++i) {
            const JsonValue* targetsValue = primitives->at(i).find("targets");
            if (nullptr != targetsValue && targetsValue->isArray())
                morphTargetCount = std::max(morphTargetCount, targetsValue->size());
        }
        if (morphTargetCount > 0)
            scene->morphTargets.resize(morphTargetCount);
        for (size_t i = 0; i < primitives->size(); ++i) {
            std::string primitiveError;
            if (!importPrimitive(document, bin, primitives->at(i), jointNodes, morphTargetCount, scene,
                    &haveUv, &haveUv1, &haveNormals, &haveSkin, &haveSkin2, &primitiveError)) {
                *error = primitiveError;
                return false;
            }
        }
        if (scene->triangles.empty()) {
            *error = "target mesh has no triangle primitive";
            return false;
        }
        if (!haveUv)
            scene->faceUvs.clear();
        if (!haveUv1)
            scene->vertexUvs1.clear();
        if (!haveNormals)
            scene->normals.clear();
        if (!haveSkin) {
            scene->skinning.vertexJoints.clear();
            scene->skinning.vertexWeights.clear();
            scene->skinning.boneDirections.clear();
            scene->skinIndex = -1;
            scene->skinJointNodes.clear();
            haveSkin2 = false;
        } else {
            buildBoneDirections(document, world, parents, scene->skinJointNodes, &scene->skinning);
        }
        if (!haveSkin2) {
            scene->skinning.vertexJoints2.clear();
            scene->skinning.vertexWeights2.clear();
        }
        scene->hasSkinning = haveSkin && scene->skinning.valid(scene->vertices.size());
        return true;
    }

} // namespace

const JsonValue* materialVariantMappings(const JsonValue& primitive)
{
    const auto* extensions = primitive.find("extensions");
    const auto* variants = extensions ? extensions->find("KHR_materials_variants") : nullptr;
    return variants ? variants->find("mappings") : nullptr;
}

bool isGltfPath(std::string_view path)
{
    std::ifstream stream(std::filesystem::path(path), std::ios::binary);
    if (stream) {
        uint8_t magic[4] = { 0, 0, 0, 0 };
        stream.read(reinterpret_cast<char*>(magic), 4);
        if (stream.gcount() == 4 && readLe32(magic) == kGlbMagic)
            return true;
    }
    std::string extension = std::filesystem::path(path).extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    // A .gltf is the JSON form of the same scene: loadGlbScene() parses it and
    // normalizeBuffers() folds its data: buffers into the one BIN chunk.  An
    // external .bin is reported there with a precise error instead of the OBJ
    // reader rejecting a JSON file.
    return extension == ".glb" || extension == ".gltf";
}

bool loadGlbScene(const std::string& path, GltfScene* scene, std::string* error)
{
    std::vector<uint8_t> bytes;
    if (!readWholeFile(path, &bytes, error))
        return false;
    *scene = GltfScene();
    scene->sourcePath = path;
    const bool glb = bytes.size() >= 4 && readLe32(bytes.data()) == kGlbMagic;
    if (glb) {
        if (!parseGlbBytes(bytes, &scene->json, &scene->bin, error))
            return false;
    } else {
        std::string text(bytes.begin(), bytes.end());
        while (!text.empty() && (text.back() == '\0' || text.back() == ' '))
            text.pop_back();
        if (!parseJson(text, &scene->json, error))
            return false;
    }
    scene->fromGlb = glb;
    if (!normalizeBuffers(&scene->json, &scene->bin, error))
        return false;
    if (!decodeMeshoptBufferViews(&scene->json, &scene->bin, error))
        return false;
    std::vector<Matrix4> world;
    std::vector<int> parents;
    computeWorld(scene->json, &world, &parents);
    const JsonValue* nodes = scene->json.find("nodes");
    if (nullptr == nodes || !nodes->isArray()) {
        *error = "glTF has no nodes array";
        return false;
    }
    for (size_t i = 0; i < nodes->size(); ++i) {
        const JsonValue* mesh = nodes->at(i).find("mesh");
        if (nullptr == mesh || !mesh->isNumber())
            continue;
        GltfMeshTarget target;
        target.node = static_cast<int>(i);
        target.mesh = static_cast<size_t>(mesh->asInt(0));
        target.triangleCount = meshTriangleCount(scene->json, scene->bin, target.mesh);
        if (target.triangleCount == 0)
            continue;
        scene->targets.push_back(target);
    }
    if (scene->targets.empty()) {
        *error = "the glTF scene has no triangle mesh";
        return false;
    }
    scene->selected = 0;
    for (size_t i = 1; i < scene->targets.size(); ++i) {
        if (scene->targets[i].triangleCount > scene->targets[scene->selected].triangleCount)
            scene->selected = i;
    }
    if (!importTarget(scene->json, scene->bin, world, parents, scene, error)) {
        scene->targets.clear();
        return false;
    }
    buildMaterialNames(scene->json, scene);
    return true;
}

void makeEmptyGltfScene(GltfScene* scene)
{
    *scene = GltfScene();
    scene->json = JsonValue::makeObject();
    JsonValue& document = scene->json;
    JsonValue asset = JsonValue::makeObject();
    asset.set("version", JsonValue::makeString("2.0"));
    asset.set("generator", JsonValue::makeString(std::string("AutoRemesher ") + AR_VERSION + "+" + AR_GIT_DESCRIBE));
    document.set("asset", std::move(asset));
    document.set("scene", JsonValue::makeInt(0));
    JsonValue scenes = JsonValue::makeArray();
    JsonValue sceneEntry = JsonValue::makeObject();
    JsonValue sceneNodes = JsonValue::makeArray();
    sceneNodes.push(JsonValue::makeInt(0));
    sceneEntry.set("nodes", std::move(sceneNodes));
    scenes.push(std::move(sceneEntry));
    document.set("scenes", std::move(scenes));
    JsonValue nodes = JsonValue::makeArray();
    JsonValue node = JsonValue::makeObject();
    node.set("mesh", JsonValue::makeInt(0));
    node.set("name", JsonValue::makeString("autoremesher"));
    nodes.push(std::move(node));
    document.set("nodes", std::move(nodes));
    JsonValue meshes = JsonValue::makeArray();
    JsonValue mesh = JsonValue::makeObject();
    mesh.set("name", JsonValue::makeString("autoremesher"));
    mesh.set("primitives", JsonValue::makeArray());
    meshes.push(std::move(mesh));
    document.set("meshes", std::move(meshes));
    document.set("accessors", JsonValue::makeArray());
    document.set("bufferViews", JsonValue::makeArray());
    JsonValue buffers = JsonValue::makeArray();
    JsonValue buffer = JsonValue::makeObject();
    buffer.set("byteLength", JsonValue::makeInt(0));
    buffers.push(std::move(buffer));
    document.set("buffers", std::move(buffers));
    GltfMeshTarget target;
    target.mesh = 0;
    target.node = 0;
    target.triangleCount = 0;
    scene->targets.push_back(target);
    scene->selected = 0;
    scene->fromGlb = false;
}

void populateGltfBoneDirections(const JsonValue& document,
    const std::vector<int>& skinJointNodes,
    AutoRemesher::SkinningData* skinning)
{
    if (nullptr == skinning || skinJointNodes.empty())
        return;
    std::vector<Matrix4> world;
    std::vector<int> parents;
    computeWorld(document, &world, &parents);
    buildBoneDirections(document, world, parents, skinJointNodes, skinning);
}

bool importGltfMesh(GltfScene* scene, size_t targetIndex, std::string* error)
{
    if (nullptr == scene || targetIndex >= scene->targets.size()) {
        *error = "mesh target index is out of range";
        return false;
    }
    scene->selected = targetIndex;
    scene->vertices.clear();
    scene->triangles.clear();
    scene->normals.clear();
    scene->faceUvs.clear();
    scene->faceMaterialIds.clear();
    scene->skinning = AutoRemesher::SkinningData();
    scene->hasSkinning = false;
    scene->skinIndex = -1;
    scene->skinJointNodes.clear();
    scene->vertexColors.clear();
    scene->vertexColorComponents = 0;
    scene->morphTargets.clear();
    scene->vertexUvs1.clear();
    scene->customAttributes.clear();
    std::vector<Matrix4> world;
    std::vector<int> parents;
    computeWorld(scene->json, &world, &parents);
    if (!importTarget(scene->json, scene->bin, world, parents, scene, error))
        return false;
    buildMaterialNames(scene->json, scene);
    return true;
}

bool readGlbMeshPolygons(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* faces,
    std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs,
    std::string* error)
{
    std::vector<uint8_t> bytes;
    if (!readWholeFile(path, &bytes, error))
        return false;
    JsonValue document;
    std::vector<uint8_t> bin;
    const bool glb = bytes.size() >= 4 && readLe32(bytes.data()) == kGlbMagic;
    if (glb) {
        if (!parseGlbBytes(bytes, &document, &bin, error))
            return false;
    } else {
        const std::string text(bytes.begin(), bytes.end());
        if (!parseJson(text, &document, error))
            return false;
    }
    if (!normalizeBuffers(&document, &bin, error))
        return false;
    if (!decodeMeshoptBufferViews(&document, &bin, error))
        return false;
    const JsonValue* meshes = document.find("meshes");
    if (nullptr == meshes || !meshes->isArray()) {
        *error = "glTF has no meshes array";
        return false;
    }
    size_t meshIndex = static_cast<size_t>(-1);
    const JsonValue* quadBlock = nullptr;
    for (size_t i = 0; i < meshes->size(); ++i) {
        const JsonValue* extras = meshes->at(i).find("extras");
        const JsonValue* block = nullptr != extras ? extras->find("AR_quads") : nullptr;
        if (nullptr != block) {
            meshIndex = i;
            quadBlock = block;
            break;
        }
    }
    if (nullptr == quadBlock) {
        *error = "the GLB carries no AR_quads block";
        return false;
    }
    const JsonValue* primitives = meshes->at(meshIndex).find("primitives");
    if (nullptr == primitives || !primitives->isArray() || primitives->size() == 0) {
        *error = "the GLB mesh has no primitives";
        return false;
    }
    const JsonValue* attributes = primitives->at(0).find("attributes");
    const JsonValue* position = nullptr != attributes ? attributes->find("POSITION") : nullptr;
    if (nullptr == position) {
        *error = "the GLB primitive has no POSITION";
        return false;
    }
    std::vector<float> positions;
    const int posAccIdx = static_cast<int>(position->asInt(-1));
    if (!readAccessorFloat(document, bin, posAccIdx, 3, &positions, error))
        return false;
    bool quantizedPosition = false;
    if (const JsonValue* accs = document.find("accessors"); nullptr != accs && accs->isArray()
        && posAccIdx >= 0 && static_cast<size_t>(posAccIdx) < accs->size()) {
        const JsonValue* ct = accs->at(static_cast<size_t>(posAccIdx)).find("componentType");
        quantizedPosition = nullptr != ct && ct->asInt(5126) != 5126;
    }
    Matrix4 quantTransform;
    bool applyQuantTransform = false;
    if (quantizedPosition) {
        if (const JsonValue* nodes = document.find("nodes"); nullptr != nodes && nodes->isArray()) {
            for (size_t ni = 0; ni < nodes->size(); ++ni) {
                const JsonValue* nm = nodes->at(ni).find("mesh");
                if (nullptr != nm && nm->isNumber() && static_cast<size_t>(nm->asInt(-1)) == meshIndex) {
                    quantTransform = localTransform(nodes->at(ni));
                    applyQuantTransform = true;
                    break;
                }
            }
        }
    }
    vertices->clear();
    vertices->reserve(positions.size() / 3);
    for (size_t i = 0; i + 2 < positions.size(); i += 3) {
        double px = positions[i];
        double py = positions[i + 1];
        double pz = positions[i + 2];
        if (applyQuantTransform) {
            const double x = quantTransform.m[0] * px + quantTransform.m[4] * py + quantTransform.m[8] * pz + quantTransform.m[12];
            const double y = quantTransform.m[1] * px + quantTransform.m[5] * py + quantTransform.m[9] * pz + quantTransform.m[13];
            const double z = quantTransform.m[2] * px + quantTransform.m[6] * py + quantTransform.m[10] * pz + quantTransform.m[14];
            px = x;
            py = y;
            pz = z;
        }
        vertices->push_back(AutoRemesher::Vector3(px, py, pz));
    }
    std::vector<float> uvs;
    const JsonValue* uvValue = nullptr != attributes ? attributes->find("TEXCOORD_0") : nullptr;
    if (nullptr != uvValue && uvValue->isNumber()) {
        std::string uvError;
        if (!readAccessorFloat(document, bin, static_cast<int>(uvValue->asInt(-1)), 2, &uvs, &uvError) || uvs.size() != vertices->size() * 2)
            uvs.clear();
    }
    const JsonValue* sizesValue = quadBlock->find("faceSizesAccessor");
    const JsonValue* cornersValue = quadBlock->find("faceCornersAccessor");
    if (nullptr == sizesValue || nullptr == cornersValue) {
        *error = "AR_quads is missing its accessor indices";
        return false;
    }
    std::vector<uint32_t> sizes;
    std::vector<uint32_t> corners;
    if (!readAccessorUint(document, bin, static_cast<int>(sizesValue->asInt(-1)), 1, &sizes, error)
        || !readAccessorUint(document, bin, static_cast<int>(cornersValue->asInt(-1)), 1, &corners, error))
        return false;
    faces->clear();
    faceUvs->clear();
    size_t cursor = 0;
    for (const uint32_t size : sizes) {
        if (size < 3 || cursor + size > corners.size()) {
            *error = "AR_quads is inconsistent";
            return false;
        }
        std::vector<size_t> face;
        face.reserve(size);
        std::vector<AutoRemesher::Vector2> uvCorners;
        uvCorners.reserve(size);
        for (size_t k = 0; k < size; ++k) {
            const uint32_t corner = corners[cursor + k];
            if (corner >= vertices->size()) {
                *error = "AR_quads corner index is out of range";
                return false;
            }
            face.push_back(corner);
            if (!uvs.empty())
                uvCorners.push_back(AutoRemesher::Vector2(uvs[corner * 2], uvs[corner * 2 + 1]));
        }
        faces->push_back(std::move(face));
        if (!uvs.empty())
            faceUvs->push_back(std::move(uvCorners));
        cursor += size;
    }
    if (cursor != corners.size()) {
        *error = "AR_quads is inconsistent";
        return false;
    }
    return true;
}

} // namespace cli
