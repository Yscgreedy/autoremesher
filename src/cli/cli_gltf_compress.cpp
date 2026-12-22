#include "cli_gltf_compress.h"
#include "cli_bytes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <meshoptimizer.h>
#include <set>
#include <unordered_map>

namespace cli {

namespace {

    size_t appendAlignedBufferView(JsonValue* document, std::vector<uint8_t>* bin,
        const void* data, size_t bytes, int target, size_t byteStride)
    {
        while (bin->size() % 4 != 0)
            bin->push_back(0);
        JsonValue* views = document->find("bufferViews");
        if (nullptr == views || !views->isArray())
            views = &document->set("bufferViews", JsonValue::makeArray());
        const size_t index = views->size();
        JsonValue view = JsonValue::makeObject();
        view.set("buffer", JsonValue::makeInt(0));
        view.set("byteOffset", JsonValue::makeInt(static_cast<long long>(bin->size())));
        view.set("byteLength", JsonValue::makeInt(static_cast<long long>(bytes)));
        if (byteStride > 0)
            view.set("byteStride", JsonValue::makeInt(static_cast<long long>(byteStride)));
        if (target > 0)
            view.set("target", JsonValue::makeInt(target));
        views->push(std::move(view));
        const uint8_t* start = static_cast<const uint8_t*>(data);
        bin->insert(bin->end(), start, start + bytes);
        return index;
    }

    size_t appendIntBoundsAccessor(JsonValue* document, size_t bufferView, int componentType,
        const char* type, size_t count, bool normalized,
        const long long* minVals, const long long* maxVals, size_t boundCount)
    {
        JsonValue* accessors = document->find("accessors");
        if (nullptr == accessors || !accessors->isArray())
            accessors = &document->set("accessors", JsonValue::makeArray());
        JsonValue accessor = JsonValue::makeObject();
        accessor.set("bufferView", JsonValue::makeInt(static_cast<long long>(bufferView)));
        accessor.set("componentType", JsonValue::makeInt(componentType));
        accessor.set("count", JsonValue::makeInt(static_cast<long long>(count)));
        accessor.set("type", JsonValue::makeString(type));
        if (normalized)
            accessor.set("normalized", JsonValue::makeBool(true));
        if (nullptr != minVals && nullptr != maxVals && boundCount > 0) {
            JsonValue minArr = JsonValue::makeArray();
            JsonValue maxArr = JsonValue::makeArray();
            for (size_t i = 0; i < boundCount; ++i) {
                minArr.push(JsonValue::makeInt(minVals[i]));
                maxArr.push(JsonValue::makeInt(maxVals[i]));
            }
            accessor.set("min", std::move(minArr));
            accessor.set("max", std::move(maxArr));
        }
        accessors->push(std::move(accessor));
        return accessors->size() - 1;
    }

    void ensureExtensionInArray(JsonValue* document, const char* arrayKey, const char* extName)
    {
        JsonValue* arr = document->find(arrayKey);
        if (nullptr == arr || !arr->isArray())
            arr = &document->set(arrayKey, JsonValue::makeArray());
        for (size_t i = 0; i < arr->size(); ++i) {
            if (arr->at(i).isString() && arr->at(i).text == extName)
                return;
        }
        arr->push(JsonValue::makeString(extName));
    }

    size_t accessorComponentBytes(int componentType)
    {
        switch (componentType) {
        case 5120:
        case 5121:
            return 1;
        case 5122:
        case 5123:
            return 2;
        case 5125:
        case 5126:
            return 4;
        default:
            return 0;
        }
    }

    size_t accessorComponentCount(std::string_view type)
    {
        if (type == "SCALAR")
            return 1;
        if (type == "VEC2")
            return 2;
        if (type == "VEC3")
            return 3;
        if (type == "VEC4" || type == "MAT2")
            return 4;
        if (type == "MAT3")
            return 9;
        if (type == "MAT4")
            return 16;
        return 0;
    }

    struct MeshoptCandidate {
        enum class Mode {
            None,
            Attributes,
            Triangles,
            Indices,
        };
        Mode mode = Mode::None;
        size_t count = 0;
        size_t stride = 0;
        int componentType = 0;
        bool conflict = false;
    };

    void markCandidate(std::vector<MeshoptCandidate>* candidates,
        const JsonValue& accessors,
        const JsonValue& views,
        long long accessorIndex,
        MeshoptCandidate::Mode mode)
    {
        if (accessorIndex < 0 || static_cast<size_t>(accessorIndex) >= accessors.size())
            return;
        const JsonValue& acc = accessors.at(static_cast<size_t>(accessorIndex));
        if (nullptr != acc.find("sparse"))
            return;
        const JsonValue* bvVal = acc.find("bufferView");
        if (nullptr == bvVal || !bvVal->isNumber())
            return;
        const long long bvIdx = bvVal->asInt(-1);
        if (bvIdx < 0 || static_cast<size_t>(bvIdx) >= views.size())
            return;
        const JsonValue& view = views.at(static_cast<size_t>(bvIdx));
        MeshoptCandidate& cand = (*candidates)[static_cast<size_t>(bvIdx)];
        if (cand.conflict)
            return;

        const long long accOffset = nullptr != acc.find("byteOffset") ? acc.find("byteOffset")->asInt(0) : 0;
        if (accOffset != 0) {
            cand.conflict = true;
            return;
        }
        const JsonValue* ctVal = acc.find("componentType");
        const JsonValue* typeVal = acc.find("type");
        const JsonValue* countVal = acc.find("count");
        if (nullptr == ctVal || nullptr == typeVal || !typeVal->isString() || nullptr == countVal) {
            cand.conflict = true;
            return;
        }
        const int compType = static_cast<int>(ctVal->asInt(0));
        const size_t elemBytes = accessorComponentBytes(compType) * accessorComponentCount(typeVal->text);
        const long long rawStride = nullptr != view.find("byteStride") ? view.find("byteStride")->asInt(0) : 0;
        const size_t stride = rawStride > 0 ? static_cast<size_t>(rawStride) : elemBytes;
        const long long rawCount = countVal->asInt(0);
        const long long viewLen = nullptr != view.find("byteLength") ? view.find("byteLength")->asInt(0) : 0;
        if (elemBytes == 0 || stride == 0 || rawCount <= 0 || static_cast<size_t>(rawCount) * stride != static_cast<size_t>(viewLen)) {
            cand.conflict = true;
            return;
        }
        if (mode == MeshoptCandidate::Mode::Attributes) {
            if (stride % 4 != 0 || stride > 256) {
                cand.conflict = true;
                return;
            }
        } else {
            if (stride != 2 && stride != 4) {
                cand.conflict = true;
                return;
            }
            if (mode == MeshoptCandidate::Mode::Triangles && (rawCount % 3 != 0)) {
                cand.conflict = true;
                return;
            }
        }
        if (cand.mode != MeshoptCandidate::Mode::None) {
            if (cand.mode != mode || cand.count != static_cast<size_t>(rawCount) || cand.stride != stride) {
                cand.conflict = true;
                return;
            }
            return;
        }
        cand.mode = mode;
        cand.count = static_cast<size_t>(rawCount);
        cand.stride = stride;
        cand.componentType = compType;
    }

    void markIneligibleBufferView(std::vector<MeshoptCandidate>* candidates, long long bvIdx)
    {
        if (bvIdx >= 0 && static_cast<size_t>(bvIdx) < candidates->size())
            (*candidates)[static_cast<size_t>(bvIdx)].conflict = true;
    }

} // namespace

void addGltfExtension(JsonValue* document, const char* name, bool required)
{
    if (nullptr == document || nullptr == name)
        return;
    ensureExtensionInArray(document, "extensionsUsed", name);
    if (required)
        ensureExtensionInArray(document, "extensionsRequired", name);
}

bool canQuantizeMeshPositions(const JsonValue& document, size_t meshIndex, bool exportSkin)
{
    if (exportSkin)
        return false;
    const JsonValue* nodes = document.find("nodes");
    if (nullptr == nodes || !nodes->isArray())
        return false;
    std::set<size_t> meshNodes;
    for (size_t i = 0; i < nodes->size(); ++i) {
        const JsonValue& node = nodes->at(i);
        const JsonValue* nodeMesh = node.find("mesh");
        if (nullptr == nodeMesh || !nodeMesh->isNumber())
            continue;
        if (static_cast<size_t>(nodeMesh->asInt(-1)) != meshIndex)
            continue;
        if (nullptr != node.find("skin"))
            return false;
        meshNodes.insert(i);
    }
    if (meshNodes.empty())
        return false;

    const JsonValue* animations = document.find("animations");
    if (nullptr != animations && animations->isArray()) {
        for (size_t a = 0; a < animations->size(); ++a) {
            const JsonValue* channels = animations->at(a).find("channels");
            if (nullptr == channels || !channels->isArray())
                continue;
            for (size_t c = 0; c < channels->size(); ++c) {
                const JsonValue* target = channels->at(c).find("target");
                if (nullptr == target || !target->isObject())
                    continue;
                const JsonValue* nodeVal = target->find("node");
                if (nullptr != nodeVal && nodeVal->isNumber()) {
                    const long long nodeIdx = nodeVal->asInt(-1);
                    if (nodeIdx >= 0 && meshNodes.contains(static_cast<size_t>(nodeIdx)))
                        return false;
                }
            }
        }
    }
    return true;
}

size_t appendQuantizedPositionAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& positions,
    const std::vector<std::vector<float>>& morphPositions,
    GltfPositionQuantization* outQuant)
{
    const size_t vertexCount = positions.size() / 3;
    double minP[3] = { 0.0, 0.0, 0.0 };
    double maxP[3] = { 0.0, 0.0, 0.0 };
    if (vertexCount > 0) {
        for (int c = 0; c < 3; ++c) {
            minP[c] = positions[static_cast<size_t>(c)];
            maxP[c] = positions[static_cast<size_t>(c)];
        }
        for (size_t i = 1; i < vertexCount; ++i) {
            for (int c = 0; c < 3; ++c) {
                const double v = positions[i * 3 + static_cast<size_t>(c)];
                minP[c] = std::min(minP[c], v);
                maxP[c] = std::max(maxP[c], v);
            }
        }
    }
    double extent = std::max({ maxP[0] - minP[0], maxP[1] - minP[1], maxP[2] - minP[2] });
    for (const std::vector<float>& deltas : morphPositions) {
        for (const float d : deltas) {
            if (std::isfinite(d))
                extent = std::max(extent, std::fabs(static_cast<double>(d)));
        }
    }
    const double scale = extent > 1e-12 ? extent : 1.0;

    std::vector<uint16_t> packed(vertexCount * 4, 0u);
    long long minQ[3] = { 65535, 65535, 65535 };
    long long maxQ[3] = { 0, 0, 0 };
    if (vertexCount == 0) {
        minQ[0] = minQ[1] = minQ[2] = 0;
    }
    for (size_t i = 0; i < vertexCount; ++i) {
        for (int c = 0; c < 3; ++c) {
            const double norm = (static_cast<double>(positions[i * 3 + static_cast<size_t>(c)]) - minP[c]) / scale;
            const int q = meshopt_quantizeUnorm(static_cast<float>(std::clamp(norm, 0.0, 1.0)), 16);
            const uint16_t uq = static_cast<uint16_t>(std::clamp(q, 0, 65535));
            packed[i * 4 + static_cast<size_t>(c)] = uq;
            minQ[c] = std::min(minQ[c], static_cast<long long>(uq));
            maxQ[c] = std::max(maxQ[c], static_cast<long long>(uq));
        }
        packed[i * 4 + 3] = 0u;
    }

    if (nullptr != outQuant) {
        outQuant->applied = true;
        outQuant->translate[0] = minP[0];
        outQuant->translate[1] = minP[1];
        outQuant->translate[2] = minP[2];
        outQuant->scale = scale;
    }

    const size_t view = appendAlignedBufferView(document, bin, packed.data(), packed.size() * sizeof(uint16_t), 34962, 8);
    return appendIntBoundsAccessor(document, view, 5123, "VEC3", vertexCount, true, minQ, maxQ, 3);
}

void applyPositionQuantizationToNodes(JsonValue* document,
    size_t meshIndex,
    const GltfPositionQuantization& quant)
{
    if (nullptr == document || !quant.applied)
        return;
    JsonValue* nodes = document->find("nodes");
    if (nullptr == nodes || !nodes->isArray())
        return;

    const double tx = quant.translate[0];
    const double ty = quant.translate[1];
    const double tz = quant.translate[2];
    const double s = quant.scale;
    // Column-major dequantization matrix: M_dq = T(t) * S(s, s, s).
    const double dq[16] = {
        s, 0.0, 0.0, 0.0,
        0.0, s, 0.0, 0.0,
        0.0, 0.0, s, 0.0,
        tx, ty, tz, 1.0
    };

    for (size_t i = 0; i < nodes->size(); ++i) {
        JsonValue& node = nodes->at(i);
        const JsonValue* nodeMesh = node.find("mesh");
        if (nullptr == nodeMesh || !nodeMesh->isNumber())
            continue;
        if (static_cast<size_t>(nodeMesh->asInt(-1)) != meshIndex)
            continue;

        const JsonValue* matVal = node.find("matrix");
        if (nullptr != matVal && matVal->isArray() && matVal->size() == 16) {
            double oldM[16];
            for (size_t k = 0; k < 16; ++k)
                oldM[k] = matVal->at(k).asNumber(0.0);
            JsonValue newMat = JsonValue::makeArray();
            for (int col = 0; col < 4; ++col) {
                for (int row = 0; row < 4; ++row) {
                    double acc = 0.0;
                    for (int k = 0; k < 4; ++k)
                        acc += oldM[k * 4 + row] * dq[col * 4 + k];
                    newMat.push(JsonValue::makeNumber(acc));
                }
            }
            node.set("matrix", std::move(newMat));
            continue;
        }

        double oldT[3] = { 0.0, 0.0, 0.0 };
        if (const JsonValue* tVal = node.find("translation"); nullptr != tVal && tVal->isArray() && tVal->size() == 3) {
            for (size_t k = 0; k < 3; ++k)
                oldT[k] = tVal->at(k).asNumber(0.0);
        }
        double oldS[3] = { 1.0, 1.0, 1.0 };
        if (const JsonValue* sVal = node.find("scale"); nullptr != sVal && sVal->isArray() && sVal->size() == 3) {
            for (size_t k = 0; k < 3; ++k)
                oldS[k] = sVal->at(k).asNumber(1.0);
        }
        double rx = 0.0, ry = 0.0, rz = 0.0, rw = 1.0;
        if (const JsonValue* rVal = node.find("rotation"); nullptr != rVal && rVal->isArray() && rVal->size() == 4) {
            rx = rVal->at(0).asNumber(0.0);
            ry = rVal->at(1).asNumber(0.0);
            rz = rVal->at(2).asNumber(0.0);
            rw = rVal->at(3).asNumber(1.0);
        }
        // st = S_old * translate
        const double stx = oldS[0] * tx;
        const double sty = oldS[1] * ty;
        const double stz = oldS[2] * tz;
        // R_old * st
        const double xx = rx * rx, yy = ry * ry, zz = rz * rz;
        const double xy = rx * ry, xz = rx * rz, yz = ry * rz;
        const double wx = rw * rx, wy = rw * ry, wz = rw * rz;
        const double rtx = (1.0 - 2.0 * (yy + zz)) * stx + (2.0 * (xy - wz)) * sty + (2.0 * (xz + wy)) * stz;
        const double rty = (2.0 * (xy + wz)) * stx + (1.0 - 2.0 * (xx + zz)) * sty + (2.0 * (yz - wx)) * stz;
        const double rtz = (2.0 * (xz - wy)) * stx + (2.0 * (yz + wx)) * sty + (1.0 - 2.0 * (xx + yy)) * stz;

        JsonValue newT = JsonValue::makeArray();
        newT.push(JsonValue::makeNumber(oldT[0] + rtx));
        newT.push(JsonValue::makeNumber(oldT[1] + rty));
        newT.push(JsonValue::makeNumber(oldT[2] + rtz));
        node.set("translation", std::move(newT));

        JsonValue newS = JsonValue::makeArray();
        newS.push(JsonValue::makeNumber(oldS[0] * s));
        newS.push(JsonValue::makeNumber(oldS[1] * s));
        newS.push(JsonValue::makeNumber(oldS[2] * s));
        node.set("scale", std::move(newS));
    }
}

size_t appendQuantizedMorphPositionAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& deltas,
    double positionScale)
{
    const size_t vertexCount = deltas.size() / 3;
    const double invScale = positionScale > 1e-12 ? (1.0 / positionScale) : 1.0;
    std::vector<int16_t> packed(vertexCount * 4, 0);
    long long minQ[3] = { 32767, 32767, 32767 };
    long long maxQ[3] = { -32767, -32767, -32767 };
    if (vertexCount == 0) {
        minQ[0] = minQ[1] = minQ[2] = 0;
        maxQ[0] = maxQ[1] = maxQ[2] = 0;
    }
    for (size_t i = 0; i < vertexCount; ++i) {
        for (int c = 0; c < 3; ++c) {
            const double norm = std::clamp(static_cast<double>(deltas[i * 3 + static_cast<size_t>(c)]) * invScale, -1.0, 1.0);
            const int q = meshopt_quantizeSnorm(static_cast<float>(norm), 16);
            const int16_t sq = static_cast<int16_t>(std::clamp(q, -32767, 32767));
            packed[i * 4 + static_cast<size_t>(c)] = sq;
            minQ[c] = std::min(minQ[c], static_cast<long long>(sq));
            maxQ[c] = std::max(maxQ[c], static_cast<long long>(sq));
        }
        packed[i * 4 + 3] = 0;
    }
    const size_t view = appendAlignedBufferView(document, bin, packed.data(), packed.size() * sizeof(int16_t), 34962, 8);
    return appendIntBoundsAccessor(document, view, 5122, "VEC3", vertexCount, true, minQ, maxQ, 3);
}

size_t appendQuantizedNormalAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& normals)
{
    const size_t vertexCount = normals.size() / 3;
    std::vector<int8_t> packed(vertexCount * 4, 0);
    for (size_t i = 0; i < vertexCount; ++i) {
        for (int c = 0; c < 3; ++c) {
            const float v = std::clamp(normals[i * 3 + static_cast<size_t>(c)], -1.0f, 1.0f);
            packed[i * 4 + static_cast<size_t>(c)] = static_cast<int8_t>(std::clamp(meshopt_quantizeSnorm(v, 8), -127, 127));
        }
        packed[i * 4 + 3] = 0;
    }
    const size_t view = appendAlignedBufferView(document, bin, packed.data(), packed.size(), 34962, 4);
    return appendIntBoundsAccessor(document, view, 5120, "VEC3", vertexCount, true, nullptr, nullptr, 0);
}

size_t appendQuantizedTangentAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& tangents)
{
    const size_t vertexCount = tangents.size() / 4;
    std::vector<int8_t> packed(vertexCount * 4, 0);
    for (size_t i = 0; i < vertexCount; ++i) {
        for (int c = 0; c < 3; ++c) {
            const float v = std::clamp(tangents[i * 4 + static_cast<size_t>(c)], -1.0f, 1.0f);
            packed[i * 4 + static_cast<size_t>(c)] = static_cast<int8_t>(std::clamp(meshopt_quantizeSnorm(v, 8), -127, 127));
        }
        packed[i * 4 + 3] = tangents[i * 4 + 3] < 0.0f ? static_cast<int8_t>(-127) : static_cast<int8_t>(127);
    }
    const size_t view = appendAlignedBufferView(document, bin, packed.data(), packed.size(), 34962, 4);
    return appendIntBoundsAccessor(document, view, 5120, "VEC4", vertexCount, true, nullptr, nullptr, 0);
}

bool canQuantizeUvs(const std::vector<float>& uvs)
{
    if (uvs.empty())
        return false;
    for (const float v : uvs) {
        if (!std::isfinite(v) || v < 0.0f || v > 1.0f)
            return false;
    }
    return true;
}

size_t appendQuantizedUvAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& uvs)
{
    const size_t vertexCount = uvs.size() / 2;
    std::vector<uint16_t> packed(vertexCount * 2, 0u);
    for (size_t i = 0; i < uvs.size(); ++i) {
        const float v = std::clamp(uvs[i], 0.0f, 1.0f);
        packed[i] = static_cast<uint16_t>(std::clamp(meshopt_quantizeUnorm(v, 16), 0, 65535));
    }
    const size_t view = appendAlignedBufferView(document, bin, packed.data(), packed.size() * sizeof(uint16_t), 34962, 4);
    return appendIntBoundsAccessor(document, view, 5123, "VEC2", vertexCount, true, nullptr, nullptr, 0);
}

std::array<size_t, 2> appendQuantizedWeightAccessors(JsonValue* document,
    std::vector<uint8_t>* bin, const std::vector<float>& weights,
    const std::vector<float>* secondaryWeights)
{
    const size_t setCount = secondaryWeights == nullptr ? 1 : 2;
    const size_t slotCount = setCount * 4;
    const std::array<const std::vector<float>*, 2> sets { &weights, secondaryWeights };
    std::array<std::vector<uint16_t>, 2> packed;
    for (size_t set = 0; set < setCount; ++set)
        packed[set].resize(weights.size());
    for (size_t base = 0; base < weights.size(); base += 4) {
        std::array<double, 8> positive {};
        double sum = 0.0;
        size_t largest = 0;
        for (size_t slot = 0; slot < slotCount; ++slot) {
            const float raw = (*sets[slot / 4])[base + slot % 4];
            positive[slot] = std::isfinite(raw) && raw > 0.0f ? static_cast<double>(raw) : 0.0;
            sum += positive[slot];
            if (positive[slot] > positive[largest])
                largest = slot;
        }
        if (sum == 0.0)
            continue;
        int remaining = 65535;
        for (size_t slot = 0; slot < slotCount; ++slot) {
            const int q = meshopt_quantizeUnorm(static_cast<float>(positive[slot] / sum), 16);
            packed[slot / 4][base + slot % 4] = static_cast<uint16_t>(q);
            remaining -= q;
        }
        auto& largestPacked = packed[largest / 4][base + largest % 4];
        largestPacked = static_cast<uint16_t>(static_cast<int>(largestPacked) + remaining);
    }
    std::array<size_t, 2> accessors { static_cast<size_t>(-1), static_cast<size_t>(-1) };
    for (size_t set = 0; set < setCount; ++set) {
        const size_t view = appendAlignedBufferView(document, bin, packed[set].data(),
            packed[set].size() * sizeof(uint16_t), 34962, 8);
        accessors[set] = appendIntBoundsAccessor(document, view, 5123, "VEC4", weights.size() / 4,
            true, nullptr, nullptr, 0);
    }
    return accessors;
}

size_t appendQuantizedColorAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& colors,
    size_t components)
{
    const size_t vertexCount = colors.size() / components;
    std::vector<uint8_t> packed(vertexCount * 4, 0u);
    for (size_t i = 0; i < vertexCount; ++i) {
        for (size_t c = 0; c < components; ++c) {
            const float v = std::clamp(colors[i * components + c], 0.0f, 1.0f);
            packed[i * 4 + c] = static_cast<uint8_t>(std::clamp(meshopt_quantizeUnorm(v, 8), 0, 255));
        }
    }
    const size_t view = appendAlignedBufferView(document, bin, packed.data(), packed.size(), 34962, 4);
    return appendIntBoundsAccessor(document, view, 5121, components == 3 ? "VEC3" : "VEC4", vertexCount, true, nullptr, nullptr, 0);
}

size_t appendCompactIndexAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<uint32_t>& indices,
    size_t vertexCount,
    bool isTriangleIndices)
{
    const int target = isTriangleIndices ? 34963 : 34962;
    if (vertexCount < 65535) {
        std::vector<uint16_t> narrow(indices.size(), 0u);
        for (size_t i = 0; i < indices.size(); ++i)
            narrow[i] = static_cast<uint16_t>(indices[i]);
        const size_t view = appendAlignedBufferView(document, bin, narrow.data(), narrow.size() * sizeof(uint16_t), target, 0);
        return appendIntBoundsAccessor(document, view, 5123, "SCALAR", narrow.size(), false, nullptr, nullptr, 0);
    }
    const size_t view = appendAlignedBufferView(document, bin, indices.data(), indices.size() * sizeof(uint32_t), target, 0);
    return appendIntBoundsAccessor(document, view, 5125, "SCALAR", indices.size(), false, nullptr, nullptr, 0);
}

bool applyMeshoptCompression(JsonValue* document,
    std::vector<uint8_t>* bin,
    size_t targetMeshIndex,
    std::string* error)
{
    if (nullptr == document || nullptr == bin)
        return false;
    JsonValue* views = document->find("bufferViews");
    JsonValue* accessors = document->find("accessors");
    if (nullptr == views || !views->isArray() || views->size() == 0)
        return true;

    std::vector<MeshoptCandidate> candidates(views->size());

    // Images, skins, animations and non-mesh bufferViews must stay uncompressed.
    if (const JsonValue* images = document->find("images"); nullptr != images && images->isArray()) {
        for (size_t i = 0; i < images->size(); ++i) {
            if (const JsonValue* bv = images->at(i).find("bufferView"); nullptr != bv && bv->isNumber())
                markIneligibleBufferView(&candidates, bv->asInt(-1));
        }
    }
    if (nullptr != accessors && accessors->isArray()) {
        if (const JsonValue* skins = document->find("skins"); nullptr != skins && skins->isArray()) {
            for (size_t s = 0; s < skins->size(); ++s) {
                if (const JsonValue* ibm = skins->at(s).find("inverseBindMatrices"); nullptr != ibm && ibm->isNumber()) {
                    const long long ai = ibm->asInt(-1);
                    if (ai >= 0 && static_cast<size_t>(ai) < accessors->size()) {
                        if (const JsonValue* bv = accessors->at(static_cast<size_t>(ai)).find("bufferView"); nullptr != bv && bv->isNumber())
                            markIneligibleBufferView(&candidates, bv->asInt(-1));
                    }
                }
            }
        }
        if (const JsonValue* animations = document->find("animations"); nullptr != animations && animations->isArray()) {
            for (size_t a = 0; a < animations->size(); ++a) {
                const JsonValue* samplers = animations->at(a).find("samplers");
                if (nullptr == samplers || !samplers->isArray())
                    continue;
                for (size_t s = 0; s < samplers->size(); ++s) {
                    const auto blockAcc = [&](const JsonValue* val) {
                        if (nullptr == val || !val->isNumber())
                            return;
                        const long long ai = val->asInt(-1);
                        if (ai >= 0 && static_cast<size_t>(ai) < accessors->size()) {
                            if (const JsonValue* bv = accessors->at(static_cast<size_t>(ai)).find("bufferView"); nullptr != bv && bv->isNumber())
                                markIneligibleBufferView(&candidates, bv->asInt(-1));
                        }
                    };
                    blockAcc(samplers->at(s).find("input"));
                    blockAcc(samplers->at(s).find("output"));
                }
            }
        }

        // Classify mesh attributes, triangle indices, and AR_quads index sequences.
        if (const JsonValue* meshes = document->find("meshes"); nullptr != meshes && meshes->isArray()) {
            for (size_t m = 0; m < meshes->size(); ++m) {
                if (m != targetMeshIndex)
                    continue;
                const JsonValue& mesh = meshes->at(m);
                if (const JsonValue* primitives = mesh.find("primitives"); nullptr != primitives && primitives->isArray()) {
                    for (size_t p = 0; p < primitives->size(); ++p) {
                        const JsonValue& prim = primitives->at(p);
                        if (const JsonValue* attrs = prim.find("attributes"); nullptr != attrs && attrs->isObject()) {
                            for (const auto& [attrName, attrVal] : attrs->members) {
                                (void)attrName;
                                if (attrVal.isNumber())
                                    markCandidate(&candidates, *accessors, *views, attrVal.asInt(-1), MeshoptCandidate::Mode::Attributes);
                            }
                        }
                        if (const JsonValue* idxVal = prim.find("indices"); nullptr != idxVal && idxVal->isNumber())
                            markCandidate(&candidates, *accessors, *views, idxVal->asInt(-1), MeshoptCandidate::Mode::Triangles);
                        if (const JsonValue* targets = prim.find("targets"); nullptr != targets && targets->isArray()) {
                            for (size_t t = 0; t < targets->size(); ++t) {
                                const JsonValue& target = targets->at(t);
                                if (!target.isObject())
                                    continue;
                                for (const auto& [attrName, attrVal] : target.members) {
                                    (void)attrName;
                                    if (attrVal.isNumber())
                                        markCandidate(&candidates, *accessors, *views, attrVal.asInt(-1), MeshoptCandidate::Mode::Attributes);
                                }
                            }
                        }
                    }
                }
                if (const JsonValue* extras = mesh.find("extras"); nullptr != extras && extras->isObject()) {
                    if (const JsonValue* quads = extras->find("AR_quads"); nullptr != quads && quads->isObject()) {
                        if (const JsonValue* fsVal = quads->find("faceSizesAccessor"); nullptr != fsVal && fsVal->isNumber())
                            markCandidate(&candidates, *accessors, *views, fsVal->asInt(-1), MeshoptCandidate::Mode::Indices);
                        if (const JsonValue* fcVal = quads->find("faceCornersAccessor"); nullptr != fcVal && fcVal->isNumber())
                            markCandidate(&candidates, *accessors, *views, fcVal->asInt(-1), MeshoptCandidate::Mode::Indices);
                    }
                }
            }
        }
    }

    // Locate or create the fallback buffer (always index 1 when buffers has only buffer 0).
    JsonValue* buffers = document->find("buffers");
    if (nullptr == buffers || !buffers->isArray() || buffers->size() == 0) {
        JsonValue fresh = JsonValue::makeArray();
        JsonValue buf0 = JsonValue::makeObject();
        buf0.set("byteLength", JsonValue::makeInt(static_cast<long long>(bin->size())));
        fresh.push(std::move(buf0));
        buffers = &document->set("buffers", std::move(fresh));
    }
    int fallbackBufferIndex = -1;
    for (size_t b = 1; b < buffers->size(); ++b) {
        const JsonValue* ext = buffers->at(b).find("extensions");
        const JsonValue* mo = nullptr != ext ? ext->find("EXT_meshopt_compression") : nullptr;
        if (nullptr != mo && mo->isObject() && nullptr != mo->find("fallback") && mo->find("fallback")->asBool(false)) {
            fallbackBufferIndex = static_cast<int>(b);
            break;
        }
    }

    std::vector<uint8_t> newBin;
    newBin.reserve(bin->size());
    size_t fallbackCursor = 0;
    bool anyCompressed = false;

    for (size_t i = 0; i < views->size(); ++i) {
        JsonValue& view = views->at(i);

        // Preserve already-compressed bufferViews (e.g. from an earlier mesh in multi-mesh).
        JsonValue* viewExt = view.find("extensions");
        JsonValue* existingMo = (nullptr != viewExt && viewExt->isObject()) ? viewExt->find("EXT_meshopt_compression") : nullptr;
        if (nullptr != existingMo && existingMo->isObject()) {
            const long long extBuf = nullptr != existingMo->find("buffer") ? existingMo->find("buffer")->asInt(0) : 0;
            const long long extOff = nullptr != existingMo->find("byteOffset") ? existingMo->find("byteOffset")->asInt(0) : 0;
            const long long extLen = nullptr != existingMo->find("byteLength") ? existingMo->find("byteLength")->asInt(0) : 0;
            if (extBuf == 0 && extOff >= 0 && extLen > 0 && static_cast<size_t>(extOff + extLen) <= bin->size()) {
                while (newBin.size() % 4 != 0)
                    newBin.push_back(0);
                const size_t newOff = newBin.size();
                newBin.insert(newBin.end(),
                    bin->begin() + static_cast<ptrdiff_t>(extOff),
                    bin->begin() + static_cast<ptrdiff_t>(extOff + extLen));
                existingMo->set("byteOffset", JsonValue::makeInt(static_cast<long long>(newOff)));
            }
            const long long rawLen = nullptr != view.find("byteLength") ? view.find("byteLength")->asInt(0) : 0;
            while (fallbackCursor % 4 != 0)
                ++fallbackCursor;
            view.set("byteOffset", JsonValue::makeInt(static_cast<long long>(fallbackCursor)));
            fallbackCursor += rawLen > 0 ? static_cast<size_t>(rawLen) : 0;
            anyCompressed = true;
            continue;
        }

        const long long bufIdx = nullptr != view.find("buffer") ? view.find("buffer")->asInt(0) : 0;
        if (bufIdx != 0)
            continue;

        const long long rawOff = nullptr != view.find("byteOffset") ? view.find("byteOffset")->asInt(0) : 0;
        const long long rawLen = nullptr != view.find("byteLength") ? view.find("byteLength")->asInt(0) : 0;
        const size_t oldOffset = rawOff > 0 ? static_cast<size_t>(rawOff) : 0;
        const size_t sliceLen = rawLen > 0 ? static_cast<size_t>(rawLen) : 0;
        if (oldOffset + sliceLen > bin->size()) {
            if (nullptr != error)
                *error = "bufferView " + std::to_string(i) + " runs past BIN while compressing";
            return false;
        }

        const MeshoptCandidate& cand = candidates[i];
        const bool compress = !cand.conflict && cand.mode != MeshoptCandidate::Mode::None && sliceLen > 0;
        if (!compress) {
            while (newBin.size() % 4 != 0)
                newBin.push_back(0);
            const size_t newOff = newBin.size();
            if (sliceLen > 0) {
                newBin.insert(newBin.end(),
                    bin->begin() + static_cast<ptrdiff_t>(oldOffset),
                    bin->begin() + static_cast<ptrdiff_t>(oldOffset + sliceLen));
            }
            view.set("byteOffset", JsonValue::makeInt(static_cast<long long>(newOff)));
            continue;
        }

        const uint8_t* src = bin->data() + oldOffset;
        std::vector<uint8_t> encoded;
        size_t encodedSize = 0;
        const char* modeName = nullptr;

        if (cand.mode == MeshoptCandidate::Mode::Attributes) {
            modeName = "ATTRIBUTES";
            const size_t bound = meshopt_encodeVertexBufferBound(cand.count, cand.stride);
            encoded.resize(bound);
            // EXT_meshopt_compression requires vertex codec version 0.
            encodedSize = meshopt_encodeVertexBufferLevel(encoded.data(), encoded.size(), src, cand.count, cand.stride, 2, 0);
        } else {
            std::vector<uint32_t> indices(cand.count, 0u);
            uint32_t maxIndex = 0;
            for (size_t k = 0; k < cand.count; ++k) {
                const uint32_t val = (cand.stride == 2) ? static_cast<uint32_t>(readLe16(src + k * 2)) : readLe32(src + k * 4);
                indices[k] = val;
                if (val > maxIndex)
                    maxIndex = val;
            }
            const size_t vertexBound = static_cast<size_t>(maxIndex) + 1;
            if (cand.mode == MeshoptCandidate::Mode::Triangles) {
                modeName = "TRIANGLES";
                const size_t bound = meshopt_encodeIndexBufferBound(cand.count, vertexBound);
                encoded.resize(bound);
                encodedSize = meshopt_encodeIndexBuffer(encoded.data(), encoded.size(), indices.data(), cand.count);
            } else {
                modeName = "INDICES";
                const size_t bound = meshopt_encodeIndexSequenceBound(cand.count, vertexBound);
                encoded.resize(bound);
                encodedSize = meshopt_encodeIndexSequence(encoded.data(), encoded.size(), indices.data(), cand.count);
            }
        }

        if (encodedSize == 0) {
            if (nullptr != error)
                *error = "meshopt encoding failed for bufferView " + std::to_string(i);
            return false;
        }

        if (fallbackBufferIndex < 0) {
            fallbackBufferIndex = static_cast<int>(buffers->size());
            JsonValue fb = JsonValue::makeObject();
            fb.set("byteLength", JsonValue::makeInt(0));
            JsonValue fbExt = JsonValue::makeObject();
            JsonValue fbMo = JsonValue::makeObject();
            fbMo.set("fallback", JsonValue::makeBool(true));
            fbExt.set("EXT_meshopt_compression", std::move(fbMo));
            fb.set("extensions", std::move(fbExt));
            buffers->push(std::move(fb));
        }

        while (newBin.size() % 4 != 0)
            newBin.push_back(0);
        const size_t compOffset = newBin.size();
        newBin.insert(newBin.end(), encoded.begin(), encoded.begin() + static_cast<ptrdiff_t>(encodedSize));

        while (fallbackCursor % 4 != 0)
            ++fallbackCursor;
        view.set("buffer", JsonValue::makeInt(fallbackBufferIndex));
        view.set("byteOffset", JsonValue::makeInt(static_cast<long long>(fallbackCursor)));
        view.set("byteLength", JsonValue::makeInt(static_cast<long long>(sliceLen)));
        fallbackCursor += sliceLen;

        JsonValue mo = JsonValue::makeObject();
        mo.set("buffer", JsonValue::makeInt(0));
        mo.set("byteOffset", JsonValue::makeInt(static_cast<long long>(compOffset)));
        mo.set("byteLength", JsonValue::makeInt(static_cast<long long>(encodedSize)));
        mo.set("byteStride", JsonValue::makeInt(static_cast<long long>(cand.stride)));
        mo.set("count", JsonValue::makeInt(static_cast<long long>(cand.count)));
        mo.set("mode", JsonValue::makeString(modeName));

        JsonValue* extObj = view.find("extensions");
        if (nullptr == extObj || !extObj->isObject())
            extObj = &view.set("extensions", JsonValue::makeObject());
        extObj->set("EXT_meshopt_compression", std::move(mo));
        anyCompressed = true;
    }

    while (newBin.size() % 4 != 0)
        newBin.push_back(0);
    *bin = std::move(newBin);

    if (anyCompressed && fallbackBufferIndex >= 0 && static_cast<size_t>(fallbackBufferIndex) < buffers->size()) {
        while (fallbackCursor % 4 != 0)
            ++fallbackCursor;
        buffers->at(static_cast<size_t>(fallbackBufferIndex)).set("byteLength", JsonValue::makeInt(static_cast<long long>(fallbackCursor)));
        addGltfExtension(document, "EXT_meshopt_compression", true);
    }
    return true;
}

bool decodeMeshoptBufferViews(JsonValue* document,
    std::vector<uint8_t>* bin,
    std::string* error)
{
    if (nullptr == document || nullptr == bin)
        return false;
    JsonValue* views = document->find("bufferViews");
    if (nullptr == views || !views->isArray())
        return true;

    for (size_t i = 0; i < views->size(); ++i) {
        JsonValue& view = views->at(i);
        JsonValue* ext = view.find("extensions");
        if (nullptr == ext || !ext->isObject())
            continue;
        const JsonValue* mo = ext->find("EXT_meshopt_compression");
        if (nullptr == mo || !mo->isObject())
            continue;

        const long long compBuf = nullptr != mo->find("buffer") ? mo->find("buffer")->asInt(0) : 0;
        const long long compOff = nullptr != mo->find("byteOffset") ? mo->find("byteOffset")->asInt(0) : 0;
        const long long compLen = nullptr != mo->find("byteLength") ? mo->find("byteLength")->asInt(0) : 0;
        const long long stride = nullptr != mo->find("byteStride") ? mo->find("byteStride")->asInt(0) : 0;
        const long long count = nullptr != mo->find("count") ? mo->find("count")->asInt(0) : 0;
        const JsonValue* modeVal = mo->find("mode");
        if (compBuf != 0 || compOff < 0 || compLen <= 0 || stride <= 0 || count <= 0 || nullptr == modeVal || !modeVal->isString()) {
            if (nullptr != error)
                *error = "invalid EXT_meshopt_compression metadata on bufferView " + std::to_string(i);
            return false;
        }
        if (static_cast<size_t>(compOff + compLen) > bin->size()) {
            if (nullptr != error)
                *error = "EXT_meshopt_compression slice runs past BIN on bufferView " + std::to_string(i);
            return false;
        }

        const size_t decodedBytes = static_cast<size_t>(count) * static_cast<size_t>(stride);
        std::vector<uint8_t> decoded(decodedBytes, 0u);
        const uint8_t* src = bin->data() + static_cast<size_t>(compOff);
        int rc = -1;
        if (modeVal->text == "ATTRIBUTES") {
            rc = meshopt_decodeVertexBuffer(decoded.data(), static_cast<size_t>(count), static_cast<size_t>(stride),
                src, static_cast<size_t>(compLen));
        } else if (modeVal->text == "TRIANGLES") {
            rc = meshopt_decodeIndexBuffer(decoded.data(), static_cast<size_t>(count), static_cast<size_t>(stride),
                src, static_cast<size_t>(compLen));
        } else if (modeVal->text == "INDICES") {
            rc = meshopt_decodeIndexSequence(decoded.data(), static_cast<size_t>(count), static_cast<size_t>(stride),
                src, static_cast<size_t>(compLen));
        }
        if (rc != 0) {
            if (nullptr != error)
                *error = "meshopt decoding failed on bufferView " + std::to_string(i);
            return false;
        }

        if (const JsonValue* filterVal = mo->find("filter"); nullptr != filterVal && filterVal->isString()) {
            if (filterVal->text == "OCTAHEDRAL")
                meshopt_decodeFilterOct(decoded.data(), static_cast<size_t>(count), static_cast<size_t>(stride));
            else if (filterVal->text == "QUATERNION")
                meshopt_decodeFilterQuat(decoded.data(), static_cast<size_t>(count), static_cast<size_t>(stride));
            else if (filterVal->text == "EXPONENTIAL")
                meshopt_decodeFilterExp(decoded.data(), static_cast<size_t>(count), static_cast<size_t>(stride));
        }

        while (bin->size() % 4 != 0)
            bin->push_back(0);
        const size_t newOff = bin->size();
        bin->insert(bin->end(), decoded.begin(), decoded.end());

        view.set("buffer", JsonValue::makeInt(0));
        view.set("byteOffset", JsonValue::makeInt(static_cast<long long>(newOff)));
        view.set("byteLength", JsonValue::makeInt(static_cast<long long>(decoded.size())));
        ext->remove("EXT_meshopt_compression");
    }
    const auto stripExt = [document](const char* key) {
        JsonValue* arr = document->find(key);
        if (nullptr == arr || !arr->isArray())
            return;
        JsonValue kept = JsonValue::makeArray();
        for (size_t i = 0; i < arr->size(); ++i) {
            if (arr->at(i).isString() && arr->at(i).text == "EXT_meshopt_compression")
                continue;
            kept.push(std::move(arr->at(i)));
        }
        if (kept.size() > 0)
            document->set(key, std::move(kept));
        else
            document->remove(key);
    };
    stripExt("extensionsUsed");
    stripExt("extensionsRequired");
    return true;
}

} // namespace cli
