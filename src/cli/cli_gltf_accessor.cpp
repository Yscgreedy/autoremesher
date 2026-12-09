#include "cli_gltf_accessor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

namespace cli {

bool resolveAccessor(const JsonValue& document, const std::vector<uint8_t>& bin, int index, AccessorView* out, std::string* error)
{
    const JsonValue* accessors = document.find("accessors");
    if (nullptr == accessors || !accessors->isArray() || index < 0 || static_cast<size_t>(index) >= accessors->size()) {
        *error = "accessor " + std::to_string(index) + " does not exist";
        return false;
    }
    const JsonValue& accessor = accessors->at(static_cast<size_t>(index));
    if (nullptr != accessor.find("sparse")) {
        *error = "accessor " + std::to_string(index) + " is sparse; sparse accessors are not supported";
        return false;
    }
    const JsonValue* viewIndex = accessor.find("bufferView");
    if (nullptr == viewIndex || !viewIndex->isNumber()) {
        *error = "accessor " + std::to_string(index) + " has no bufferView";
        return false;
    }
    const long long viewIdx = viewIndex->asInt(-1);
    const JsonValue* views = document.find("bufferViews");
    if (nullptr == views || !views->isArray() || viewIdx < 0 || static_cast<size_t>(viewIdx) >= views->size()) {
        *error = "accessor " + std::to_string(index) + " names a missing bufferView";
        return false;
    }
    const JsonValue& view = views->at(static_cast<size_t>(viewIdx));
    const JsonValue* componentType = accessor.find("componentType");
    const JsonValue* type = accessor.find("type");
    if (nullptr == componentType || nullptr == type || !type->isString()) {
        *error = "accessor " + std::to_string(index) + " is missing componentType or type";
        return false;
    }
    const long long componentTypeRaw = componentType->asInt(-1);
    if (componentTypeRaw < 0) {
        *error = "accessor " + std::to_string(index) + " uses an unknown component type";
        return false;
    }
    const long long countRaw = accessor.find("count") ? accessor.find("count")->asInt(0) : 0;
    if (countRaw < 0) {
        *error = "accessor " + std::to_string(index) + " has a negative count";
        return false;
    }
    out->componentType = static_cast<size_t>(componentTypeRaw);
    out->components = componentCount(type->text);
    out->count = static_cast<size_t>(countRaw);
    const JsonValue* normalized = accessor.find("normalized");
    out->normalized = nullptr != normalized && normalized->asBool(false);
    const size_t elementSize = componentSize(static_cast<int>(out->componentType)) * out->components;
    if (0 == elementSize) {
        *error = "accessor " + std::to_string(index) + " uses an unknown component type";
        return false;
    }
    const long long viewOffset = nullptr != view.find("byteOffset") ? view.find("byteOffset")->asInt(0) : 0;
    const long long accessorOffset = nullptr != accessor.find("byteOffset") ? accessor.find("byteOffset")->asInt(0) : 0;
    const long long viewLength = nullptr != view.find("byteLength") ? view.find("byteLength")->asInt(0) : 0;
    const long long byteStride = nullptr != view.find("byteStride") ? view.find("byteStride")->asInt(0) : 0;
    if (viewOffset < 0 || accessorOffset < 0 || viewLength < 0 || byteStride < 0) {
        *error = "accessor " + std::to_string(index) + " has a negative offset, length, or stride";
        return false;
    }
    out->stride = byteStride > 0 ? static_cast<size_t>(byteStride) : elementSize;
    if (out->stride < elementSize) {
        *error = "accessor " + std::to_string(index) + " byteStride is shorter than one element";
        return false;
    }
    const uint64_t binSize = static_cast<uint64_t>(bin.size());
    const uint64_t viewOff = static_cast<uint64_t>(viewOffset);
    const uint64_t accOff = static_cast<uint64_t>(accessorOffset);
    if (viewOff > binSize || accOff > binSize - viewOff) {
        *error = "accessor " + std::to_string(index) + " runs past its bufferView";
        return false;
    }
    const size_t base = static_cast<size_t>(viewOff + accOff);
    size_t needed = 0;
    if (out->count > 0) {
        if (elementSize > bin.size() || (out->count - 1) > (bin.size() - elementSize) / out->stride) {
            *error = "accessor " + std::to_string(index) + " runs past its bufferView";
            return false;
        }
        needed = (out->count - 1) * out->stride + elementSize;
    }
    if (needed > bin.size() - base) {
        *error = "accessor " + std::to_string(index) + " runs past its bufferView";
        return false;
    }
    if (viewLength > 0) {
        const uint64_t viewLen = static_cast<uint64_t>(viewLength);
        if (accOff > viewLen || static_cast<uint64_t>(needed) > viewLen - accOff) {
            *error = "accessor " + std::to_string(index) + " runs past its bufferView";
            return false;
        }
    }
    out->data = bin.data() + base;
    return true;
}

double readComponentAsDouble(const uint8_t* p, size_t componentType, bool normalized)
{
    switch (componentType) {
    case 5120: {
        const int8_t value = static_cast<int8_t>(*p);
        return normalized ? std::max(-1.0, value / 127.0) : double(value);
    }
    case 5121:
        return normalized ? double(*p) / 255.0 : double(*p);
    case 5122: {
        const int16_t value = static_cast<int16_t>(readLe16(p));
        return normalized ? std::max(-1.0, value / 32767.0) : double(value);
    }
    case 5123:
        return normalized ? double(readLe16(p)) / 65535.0 : double(readLe16(p));
    case 5125:
        return double(readLe32(p));
    case 5126:
        return double(readLeFloat(p));
    default:
        return 0.0;
    }
}

bool readAccessorFloat(const JsonValue& document, const std::vector<uint8_t>& bin, int index, size_t wanted, std::vector<float>* out, std::string* error)
{
    AccessorView view;
    if (!resolveAccessor(document, bin, index, &view, error))
        return false;
    if (view.components != wanted) {
        *error = "accessor " + std::to_string(index) + " has " + std::to_string(view.components) + " components, expected " + std::to_string(wanted);
        return false;
    }
    const size_t elementSize = componentSize(static_cast<int>(view.componentType)) * view.components;
    out->resize(view.count * wanted);
    for (size_t i = 0; i < view.count; ++i) {
        const uint8_t* element = view.data + i * view.stride;
        for (size_t c = 0; c < wanted; ++c) {
            (*out)[i * wanted + c] = static_cast<float>(readComponentAsDouble(element + c * (elementSize / wanted), view.componentType, view.normalized));
        }
    }
    return true;
}

bool readAccessorUint(const JsonValue& document, const std::vector<uint8_t>& bin, int index, size_t wanted, std::vector<uint32_t>* out, std::string* error)
{
    AccessorView view;
    if (!resolveAccessor(document, bin, index, &view, error))
        return false;
    if (view.components != wanted) {
        *error = "accessor " + std::to_string(index) + " has " + std::to_string(view.components) + " components, expected " + std::to_string(wanted);
        return false;
    }
    if (view.componentType != 5121 && view.componentType != 5123 && view.componentType != 5125) {
        *error = "accessor " + std::to_string(index) + " is not an unsigned integer accessor";
        return false;
    }
    const size_t elementSize = componentSize(static_cast<int>(view.componentType)) * view.components;
    out->resize(view.count * wanted);
    for (size_t i = 0; i < view.count; ++i) {
        const uint8_t* element = view.data + i * view.stride;
        for (size_t c = 0; c < wanted; ++c) {
            const uint8_t* p = element + c * (elementSize / wanted);
            uint32_t value = 0;
            if (view.componentType == 5121)
                value = *p;
            else if (view.componentType == 5123)
                value = readLe16(p);
            else
                value = readLe32(p);
            (*out)[i * wanted + c] = value;
        }
    }
    return true;
}
bool readColorAccessor(const JsonValue& document, const std::vector<uint8_t>& bin, int index,
    std::vector<std::array<float, 4>>* out, size_t* componentsOut, std::string* error)
{
    AccessorView view;
    if (!resolveAccessor(document, bin, index, &view, error))
        return false;
    if (view.components != 3 && view.components != 4) {
        *error = "COLOR_0 accessor " + std::to_string(index) + " must be VEC3 or VEC4";
        return false;
    }
    if (view.componentType != 5126 && view.componentType != 5121 && view.componentType != 5123) {
        *error = "COLOR_0 accessor " + std::to_string(index) + " has unsupported componentType";
        return false;
    }
    const bool normalized = (view.componentType == 5121 || view.componentType == 5123) ? true : view.normalized;
    const size_t scalarSize = componentSize(static_cast<int>(view.componentType));
    out->resize(view.count);
    for (size_t i = 0; i < view.count; ++i) {
        const uint8_t* elem = view.data + i * view.stride;
        std::array<float, 4> rgba { { 1.0f, 1.0f, 1.0f, 1.0f } };
        for (size_t c = 0; c < view.components; ++c) {
            const double val = readComponentAsDouble(elem + c * scalarSize, view.componentType, normalized);
            rgba[c] = std::isfinite(val) ? static_cast<float>(std::clamp(val, 0.0, 1.0)) : 0.0f;
        }
        (*out)[i] = rgba;
    }
    if (nullptr != componentsOut)
        *componentsOut = view.components;
    return true;
}

} // namespace cli
