#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <core/base/logging.h>

#include "cli_bytes.h"
#include "cli_gltf_scene.h"
#include "cli_json.h"
#include "cli_obj_polygon.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef AR_VERSION
#define AR_VERSION "1.4.0"
#endif

#include <oneapi/tbb/global_control.h>

#include "cli_internal.h"

namespace cli {

bool loadObj(const ObjLoadRequest& request, ObjLoadResult* result)
{
    const std::string& path = request.path;
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        result->error = "failed to open " + displayPath(path);
        return false;
    }
    if (request.readVertexColors)
        result->vertexColors.clear();
    if (request.readFaceMaterials) {
        result->faceMaterialIds.clear();
        result->materialNames.clear();
    }
    if (request.readFaceGroups) {
        result->faceGroupIds.clear();
        result->groupNames.clear();
    }
    // The two name tables are built unconditionally: the counts are part of the
    // --check-only report even when the caller asked for no per-face channel, and
    // the hint about --material-boundaries needs to know a material existed.
    std::vector<std::string> materialTable;
    std::vector<std::string> groupTable;
    // Original OBJ UVs, kept only when the caller asked: the remesher consumes
    // positions and triangles, and a bake needs the per-corner vt plus mtllib.
    std::vector<AutoRemesher::Vector2> texcoords;
    std::vector<std::vector<AutoRemesher::Vector2>> collectedFaceUvs;
    bool sawUv = false;
    bool everyCornerHasUv = true;
    if (request.readFaceCornerUvs)
        result->faceCornerUvs.clear();
    if (request.readMtlLib)
        result->mtlLib.clear();
    std::vector<AutoRemesher::Vector3> fileNormals;
    std::vector<AutoRemesher::Vector3> collectedFaceNormals;
    bool sawNormal = false;
    bool anyNormalAttached = false;
    if (request.readFaceCornerNormals)
        result->faceCornerNormals.clear();
    if (request.readSmoothingGroups) {
        result->faceSmoothingGroupIds.clear();
        result->smoothingGroupCount = 0;
    }
    std::set<int> smoothingGroupsSeen;
    int currentSmoothingGroup = 0;
    int currentMaterialId = -1;
    int currentGroupId = -1;
    const auto nameOf = [](std::string_view line, size_t offset) {
        size_t start = offset;
        while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
            ++start;
        size_t end = line.size();
        while (end > start && (line[end - 1] == ' ' || line[end - 1] == '\t'))
            --end;
        return std::string(line.substr(start, end - start));
    };
    const auto idOf = [](const std::string& name, std::vector<std::string>* table) {
        if (name.empty())
            return -1;
        const auto found = std::find(table->begin(), table->end(), name);
        if (table->end() != found)
            return static_cast<int>(found - table->begin());
        table->push_back(name);
        return static_cast<int>(table->size() - 1);
    };
    std::string line;
    size_t lineNumber = 0;
    size_t skippedFaces = 0;
    std::vector<obj_polygon::CornerTriangle> ears;
    size_t droppedCornersCount = 0;
    while (std::getline(stream, line)) {
        ++lineNumber;
        if ((lineNumber & 0x3fffu) == 0 && g_interrupted.load(std::memory_order_relaxed)) {
            result->error = "interrupted";
            return false;
        }
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() < 2)
            continue;
        const std::string_view lineView(line);
        if (lineView.starts_with("usemtl ")) {
            currentMaterialId = idOf(nameOf(lineView, 7), &materialTable);
            continue;
        }
        if (lineView.starts_with("mtllib ")) {
            if (request.readMtlLib && result->mtlLib.empty())
                result->mtlLib = nameOf(lineView, 7);
            continue;
        }
        // vt carries two or three numbers; w is ignored, as it is by every
        // consumer of a 2D layout.
        if (line.size() > 2 && line[0] == 'v' && line[1] == 't' && (line[2] == ' ' || line[2] == '\t')) {
            const char* cursor = line.c_str() + 3;
            char* end = nullptr;
            const double u = strtod(cursor, &end);
            if (end == cursor)
                continue;
            cursor = end;
            const double v = strtod(cursor, &end);
            if (end == cursor)
                continue;
            texcoords.push_back(AutoRemesher::Vector2(u, v));
            sawUv = true;
            continue;
        }
        if (request.readFaceCornerNormals && line.size() > 2 && line[0] == 'v' && line[1] == 'n'
            && (line[2] == ' ' || line[2] == '\t')) {
            const char* cursor = line.c_str() + 3;
            char* end = nullptr;
            double coords[3] = { 0.0, 0.0, 0.0 };
            bool ok = true;
            for (int axis = 0; axis < 3; ++axis) {
                coords[axis] = strtod(cursor, &end);
                if (end == cursor) {
                    ok = false;
                    break;
                }
                cursor = end;
            }
            if (ok) {
                fileNormals.push_back(AutoRemesher::Vector3(coords[0], coords[1], coords[2]));
                sawNormal = true;
            }
            continue;
        }
        // `g` and `o` share one namespace on purpose: both name a face group, and an
        // exporter is free to use either.  They never touch materialTable, so
        // --material-boundaries cannot mistake a group for a material.
        if ((line[0] == 'g' || line[0] == 'o') && (line[1] == ' ' || line[1] == '\t')) {
            currentGroupId = idOf(nameOf(lineView, 2), &groupTable);
            continue;
        }
        // OBJ smoothing groups: `s <id>` starts one, `s off` / `s 0` ends it.
        // The number is an id, not an ordinal, so it is preserved verbatim.
        if (lineView.starts_with("s ") || lineView.starts_with("s\t")) {
            const std::string token = nameOf(lineView, 1);
            int group = 0;
            if (!token.empty() && token != "off" && token != "OFF" && token != "off.0") {
                char* end = nullptr;
                const long parsed = strtol(token.c_str(), &end, 10);
                if (end != token.c_str() && parsed > 0)
                    group = static_cast<int>(parsed);
            }
            currentSmoothingGroup = group;
            if (group > 0)
                smoothingGroupsSeen.insert(group);
            continue;
        }
        if (line[0] == 'v' && (line[1] == ' ' || line[1] == '\t')) {
            const char* cursor = line.c_str() + 2;
            char* end = nullptr;
            double coordinates[3] = { 0.0, 0.0, 0.0 };
            bool ok = true;
            for (int axis = 0; axis < 3; ++axis) {
                coordinates[axis] = strtod(cursor, &end);
                if (end == cursor) {
                    ok = false;
                    break;
                }
                cursor = end;
            }
            if (ok) {
                result->vertices.push_back(AutoRemesher::Vector3(coordinates[0], coordinates[1], coordinates[2]));
                if (request.readVertexColors) {
                    double rgb[3] = { 1.0, 1.0, 1.0 };
                    bool hasColor = true;
                    for (int ch = 0; ch < 3; ++ch) {
                        rgb[ch] = strtod(cursor, &end);
                        if (end == cursor) {
                            hasColor = false;
                            break;
                        }
                        cursor = end;
                    }
                    if (!hasColor) {
                        result->vertexColors.push_back(AutoRemesher::Vector3(1.0, 1.0, 1.0));
                    } else {
                        if (rgb[0] > 1.0001 || rgb[1] > 1.0001 || rgb[2] > 1.0001) {
                            rgb[0] /= 255.0;
                            rgb[1] /= 255.0;
                            rgb[2] /= 255.0;
                        }
                        result->vertexColors.push_back(AutoRemesher::Vector3(
                            std::clamp(rgb[0], 0.0, 1.0),
                            std::clamp(rgb[1], 0.0, 1.0),
                            std::clamp(rgb[2], 0.0, 1.0)));
                    }
                }
            }
        } else if (line[0] == 'f' && (line[1] == ' ' || line[1] == '\t')) {
            const size_t vertexCount = result->vertices.size();
            std::vector<size_t> face;
            std::vector<int> faceUvIndices;
            std::vector<int> faceNormalIndices;
            const char* cursor = line.c_str() + 2;
            while (*cursor) {
                while (*cursor == ' ' || *cursor == '\t')
                    ++cursor;
                if (!*cursor)
                    break;
                char* end = nullptr;
                const long index = strtol(cursor, &end, 10);
                if (end == cursor)
                    break;
                cursor = end;
                // v/vt/vn: read the vt and vn slots before skipping the suffix.
                long uvIndex = 0;
                bool hasUvIndex = false;
                long normalIndex = 0;
                bool hasNormalIndex = false;
                if (*cursor == '/') {
                    ++cursor;
                    if (*cursor != '/') {
                        char* uvEnd = nullptr;
                        const long parsedUv = strtol(cursor, &uvEnd, 10);
                        if (uvEnd != cursor) {
                            uvIndex = parsedUv;
                            hasUvIndex = true;
                            cursor = uvEnd;
                        }
                    }
                    if (*cursor == '/') {
                        ++cursor;
                        char* normalEnd = nullptr;
                        const long parsedNormal = strtol(cursor, &normalEnd, 10);
                        if (normalEnd != cursor) {
                            normalIndex = parsedNormal;
                            hasNormalIndex = true;
                            cursor = normalEnd;
                        }
                    }
                }
                while (*cursor && *cursor != ' ' && *cursor != '\t')
                    ++cursor;
                if (0 == index)
                    continue;
                size_t resolved = 0;
                if (index > 0) {
                    resolved = static_cast<size_t>(index - 1);
                } else {
                    const size_t back = static_cast<size_t>(-index);
                    if (back > vertexCount) {
                        ++droppedCornersCount;
                        continue;
                    }
                    resolved = vertexCount - back;
                }
                if (resolved >= vertexCount) {
                    ++droppedCornersCount;
                    continue;
                }
                face.push_back(resolved);
                int resolvedUv = -1;
                if (hasUvIndex && uvIndex != 0) {
                    const long long uvCount = static_cast<long long>(texcoords.size());
                    const long long candidate = uvIndex > 0 ? uvIndex - 1 : uvCount + uvIndex;
                    if (candidate >= 0 && candidate < uvCount)
                        resolvedUv = static_cast<int>(candidate);
                }
                faceUvIndices.push_back(resolvedUv);
                if (request.readFaceCornerNormals) {
                    int resolvedNormal = -1;
                    if (hasNormalIndex && normalIndex != 0) {
                        const long long normCount = static_cast<long long>(fileNormals.size());
                        const long long candidate = normalIndex > 0 ? normalIndex - 1 : normCount + normalIndex;
                        if (candidate >= 0 && candidate < normCount)
                            resolvedNormal = static_cast<int>(candidate);
                    }
                    faceNormalIndices.push_back(resolvedNormal);
                }
            }
            const auto triangulation = obj_polygon::triangulate(result->vertices, face, &ears);
            if (triangulation == obj_polygon::Triangulation::Invalid) {
                ++skippedFaces;
                continue;
            }
            const auto emitTriangle = [&](size_t a, size_t b, size_t c) {
                result->triangles.push_back({ face[a], face[b], face[c] });
                if (request.readFaceMaterials)
                    result->faceMaterialIds.push_back(currentMaterialId);
                if (request.readFaceGroups)
                    result->faceGroupIds.push_back(currentGroupId);
                if (request.readSmoothingGroups)
                    result->faceSmoothingGroupIds.push_back(currentSmoothingGroup);
                if (request.readFaceCornerUvs) {
                    const bool complete = faceUvIndices[a] >= 0 && faceUvIndices[b] >= 0 && faceUvIndices[c] >= 0;
                    if (!complete) {
                        everyCornerHasUv = false;
                        collectedFaceUvs.emplace_back();
                    } else {
                        collectedFaceUvs.push_back({ texcoords[static_cast<size_t>(faceUvIndices[a])],
                            texcoords[static_cast<size_t>(faceUvIndices[b])],
                            texcoords[static_cast<size_t>(faceUvIndices[c])] });
                    }
                }
                if (request.readFaceCornerNormals) {
                    for (const size_t corner : { a, b, c }) {
                        const int normalIndex = faceNormalIndices[corner];
                        if (normalIndex >= 0) {
                            collectedFaceNormals.push_back(fileNormals[static_cast<size_t>(normalIndex)]);
                            anyNormalAttached = true;
                        } else {
                            collectedFaceNormals.emplace_back();
                        }
                    }
                }
            };
            if (triangulation == obj_polygon::Triangulation::Fan) {
                for (size_t i = 2; i < face.size(); ++i)
                    emitTriangle(0, i - 1, i);
            } else {
                for (const auto& [a, b, c] : ears)
                    emitTriangle(a, b, c);
            }
        }
    }
    result->droppedCorners = droppedCornersCount;
    result->skippedFaces = skippedFaces;
    // The tables are only handed out when the caller asked for the channel; the
    // counts are always reported, because they describe the file, not the request.
    result->materialGroupCount = materialTable.size();
    result->objectGroupCount = groupTable.size();
    if (request.readFaceMaterials)
        result->materialNames = std::move(materialTable);
    if (request.readFaceGroups)
        result->groupNames = std::move(groupTable);
    if (request.readSmoothingGroups)
        result->smoothingGroupCount = smoothingGroupsSeen.size();
    if (request.readFaceCornerUvs) {
        // Half a UV channel is worse than none: a mesh with some corners lacking
        // vt would bake with arbitrary zeros on those corners.
        if (sawUv && everyCornerHasUv && collectedFaceUvs.size() == result->triangles.size())
            result->faceCornerUvs = std::move(collectedFaceUvs);
        else
            result->faceCornerUvs.clear();
    }
    if (request.readFaceCornerNormals) {
        if (sawNormal && anyNormalAttached && collectedFaceNormals.size() == result->triangles.size() * 3)
            result->faceCornerNormals = std::move(collectedFaceNormals);
        else
            result->faceCornerNormals.clear();
    }
    if (result->vertices.empty() || result->triangles.empty()) {
        std::ostringstream message;
        message << "no triangle geometry in " << displayPath(path);
        if (skippedFaces)
            message << " (" << skippedFaces << " invalid or degenerate faces skipped)";
        if (droppedCornersCount)
            message << " (" << droppedCornersCount << " face corners named a missing vertex)";
        result->error = message.str();
        return false;
    }
    return true;
}

// The written OBJ read back as polygons.  loadObj triangulates because the
// remesher wants triangles, and triangulating here would erase exactly what the
// comparison is about: a quad written twice is two identical quads, but four
// identical triangles, and the edge counts differ.
bool loadObjPolygons(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* faces,
    std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs,
    std::string* error)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        *error = "failed to reopen " + displayPath(path);
        return false;
    }
    faces->clear();
    if (nullptr != faceUvs)
        faceUvs->clear();
    std::vector<AutoRemesher::Vector2> textureCoordinates;
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() < 2)
            continue;
        if (line[0] == 'v' && line[1] == 't') {
            const char* cursor = line.c_str() + 3;
            char* end = nullptr;
            const double u = strtod(cursor, &end);
            double v = 0.0;
            if (end != cursor) {
                cursor = end;
                v = strtod(cursor, &end);
            }
            textureCoordinates.push_back(AutoRemesher::Vector2(u, v));
            continue;
        }
        if (line[0] == 'v' && (line[1] == ' ' || line[1] == '\t')) {
            const char* cursor = line.c_str() + 2;
            char* end = nullptr;
            double coordinates[3] = { 0.0, 0.0, 0.0 };
            bool ok = true;
            for (int axis = 0; axis < 3; ++axis) {
                coordinates[axis] = strtod(cursor, &end);
                if (end == cursor) {
                    ok = false;
                    break;
                }
                cursor = end;
            }
            if (ok)
                vertices->push_back(AutoRemesher::Vector3(coordinates[0], coordinates[1], coordinates[2]));
        } else if (line[0] == 'f' && (line[1] == ' ' || line[1] == '\t')) {
            const size_t vertexCount = vertices->size();
            std::vector<size_t> face;
            std::vector<size_t> faceUvIndices;
            const char* cursor = line.c_str() + 2;
            while (*cursor) {
                while (*cursor == ' ' || *cursor == '\t')
                    ++cursor;
                if (!*cursor)
                    break;
                char* end = nullptr;
                const long index = strtol(cursor, &end, 10);
                if (end == cursor)
                    break;
                cursor = end;
                long uvIndex = 0;
                if (*cursor == '/') {
                    ++cursor;
                    if (*cursor != '/') {
                        uvIndex = strtol(cursor, &end, 10);
                        if (end != cursor)
                            cursor = end;
                    }
                    // Skip the normal index: this reader only needs v and vt.
                    while (*cursor && *cursor != ' ' && *cursor != '\t')
                        ++cursor;
                }
                if (0 == index)
                    continue;
                size_t resolved = 0;
                if (index > 0) {
                    resolved = static_cast<size_t>(index - 1);
                } else {
                    const size_t back = static_cast<size_t>(-index);
                    if (back > vertexCount)
                        continue;
                    resolved = vertexCount - back;
                }
                if (resolved >= vertexCount)
                    continue;
                face.push_back(resolved);
                if (uvIndex > 0)
                    faceUvIndices.push_back(static_cast<size_t>(uvIndex - 1));
                else
                    faceUvIndices.push_back((size_t)-1);
            }
            if (face.size() >= 3) {
                // The UVs are read from the file, not reconstructed from the core:
                // four modes write four different channels, and "what did I write"
                // is exactly the question this measurement answers.
                std::vector<AutoRemesher::Vector2> cornerUvs;
                if (nullptr != faceUvs) {
                    cornerUvs.resize(face.size());
                    for (size_t corner = 0; corner < face.size(); ++corner) {
                        const size_t uvIndex = faceUvIndices[corner];
                        if ((size_t)-1 != uvIndex && uvIndex < textureCoordinates.size())
                            cornerUvs[corner] = textureCoordinates[uvIndex];
                    }
                }
                faces->push_back(std::move(face));
                if (nullptr != faceUvs)
                    faceUvs->push_back(std::move(cornerUvs));
            }
        }
    }
    // An empty read is a failure, not an empty comparison: returning true here
    // used to make the report compare two zero-face meshes and call it agreement.
    if (faces->empty()) {
        *error = "no polygon faces in " + displayPath(path);
        return false;
    }
    return true;
}

std::vector<double> vertexColorsToDensityWeights(std::span<const AutoRemesher::Vector3> colors)
{
    std::vector<double> weights;
    weights.reserve(colors.size());
    for (const auto& c : colors) {
        const double t = std::clamp(c.x() - 0.5 * (c.y() + c.z()), -1.0, 1.0);
        weights.push_back(std::pow(4.0, t));
    }
    return weights;
}

bool loadDensityMap(const std::string& path,
    size_t expectedCount,
    std::vector<double>* weights,
    std::string* error)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        *error = "failed to open density map " + displayPath(path);
        return false;
    }
    weights->clear();
    weights->reserve(expectedCount);
    std::string line;
    while (std::getline(stream, line)) {
        size_t first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t' || line[first] == '\r'))
            ++first;
        if (first >= line.size() || line[first] == '#')
            continue;
        char* end = nullptr;
        const double val = strtod(line.c_str() + first, &end);
        if (end == line.c_str() + first || !std::isfinite(val)) {
            *error = "invalid density value in " + displayPath(path);
            return false;
        }
        weights->push_back(std::clamp(val, 0.25, 4.0));
    }
    if (weights->size() != expectedCount) {
        std::ostringstream oss;
        oss << "density map has " << weights->size() << " weight(s), expected " << expectedCount;
        *error = oss.str();
        return false;
    }
    return true;
}

// Area, signed volume and extent of a triangle soup.  The volume is the signed
// divergence sum, so it is only meaningful for a closed shell; a caller can tell
// by the boundary edge count in the same report.
GeometryExtent measureGeometry(std::span<const AutoRemesher::Vector3> vertices,
    std::span<const std::vector<size_t>> triangles)
{
    GeometryExtent extent;
    if (vertices.empty())
        return extent;
    extent.minimum = vertices[0];
    extent.maximum = vertices[0];
    for (const auto& vertex : vertices) {
        for (int i = 0; i < 3; ++i) {
            extent.minimum[i] = std::min(extent.minimum[i], vertex[i]);
            extent.maximum[i] = std::max(extent.maximum[i], vertex[i]);
        }
    }
    extent.diagonal = (extent.maximum - extent.minimum).length();
    const double minimumEdge = std::max(1e-12, 1e-6 * (extent.diagonal > 0.0 ? extent.diagonal : 1.0));
    std::set<std::pair<size_t, size_t>> degenerate;
    for (const auto& triangle : triangles) {
        if (triangle.size() < 3)
            continue;
        const AutoRemesher::Vector3& a = vertices[triangle[0]];
        const AutoRemesher::Vector3& b = vertices[triangle[1]];
        const AutoRemesher::Vector3& c = vertices[triangle[2]];
        extent.area += 0.5 * AutoRemesher::Vector3::crossProduct(b - a, c - a).length();
        extent.volume += AutoRemesher::Vector3::dotProduct(a, AutoRemesher::Vector3::crossProduct(b, c)) / 6.0;
        for (size_t i = 0; i < 3; ++i) {
            const size_t first = triangle[i];
            const size_t second = triangle[(i + 1) % 3];
            if ((vertices[first] - vertices[second]).length() > minimumEdge)
                continue;
            degenerate.insert(first < second ? std::make_pair(first, second)
                                             : std::make_pair(second, first));
        }
    }
    extent.degenerateEdges = degenerate.size();
    return extent;
}

// The bounding box diagonal is the only scale cue a bare mesh carries, so the
// unit is a guess about the file, not a measurement of it.  The bucket
// boundaries are chosen so a 26 cm shoe, a 2.6 m character and a 260 mm machine
// part all land in the expected bucket.

UnitGuess guessUnit(double diagonal)
{
    UnitGuess guess;
    if (!(diagonal > 0.0))
        return guess;
    if (diagonal < 1.0) {
        guess.name = "m";
        guess.scaleToMm = 1000.0;
    } else if (diagonal < 100.0) {
        guess.name = "cm";
        guess.scaleToMm = 10.0;
    } else {
        guess.name = "mm";
        guess.scaleToMm = 1.0;
    }
    return guess;
}

// --unit-hint wins over the guess: it is the caller saying "I know".
UnitGuess resolveUnit(std::string_view hint, double diagonal)
{
    UnitGuess guess = guessUnit(diagonal);
    if (hint == "mm") {
        guess.name = "mm";
        guess.scaleToMm = 1.0;
    } else if (hint == "cm") {
        guess.name = "cm";
        guess.scaleToMm = 10.0;
    } else if (hint == "m") {
        guess.name = "m";
        guess.scaleToMm = 1000.0;
    }
    return guess;
}

// Area weighted vertex normals: a quad contributes one Newell normal to each of
// its corners, so a vertex on a flat panel is not dragged around by a sliver.
std::vector<AutoRemesher::Vector3> computeVertexNormals(
    std::span<const AutoRemesher::Vector3> vertices,
    std::span<const std::vector<size_t>> faces)
{
    std::vector<AutoRemesher::Vector3> normals(vertices.size());
    for (const auto& face : faces) {
        if (face.size() < 3)
            continue;
        AutoRemesher::Vector3 normal;
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t next = (i + 1) % face.size();
            if (face[i] >= vertices.size() || face[next] >= vertices.size())
                continue;
            const AutoRemesher::Vector3& current = vertices[face[i]];
            const AutoRemesher::Vector3& following = vertices[face[next]];
            normal = normal + AutoRemesher::Vector3((current.y() - following.y()) * (current.z() + following.z()), (current.z() - following.z()) * (current.x() + following.x()), (current.x() - following.x()) * (current.y() + following.y()));
        }
        for (const size_t corner : face) {
            if (corner < normals.size())
                normals[corner] = normals[corner] + normal;
        }
    }
    for (auto& normal : normals) {
        const double length = normal.length();
        if (length > 0.0)
            normal = normal * (1.0 / length);
    }
    return normals;
}

// Renaming onto an existing file is part of the contract: a pipeline that reruns
// into the same path has to get the new mesh, not "failed to move".  std::rename
// replaces the target on POSIX but fails on Windows the moment it exists, which
// made the second run of any fixed-name SOP fail with exit 3.  Trying the rename
// first and removing the destination as a fallback keeps the POSIX path atomic
// and gives Windows the replace it needs, using only <cstdio> - the layering gate
// forbids platform headers here (tools/check_boundaries.py, rule R3).
bool replaceFile(const std::string& from, const std::string& to)
{
    if (0 == std::rename(from.c_str(), to.c_str()))
        return true;
    if (0 != std::remove(to.c_str()))
        return false;
    return 0 == std::rename(from.c_str(), to.c_str());
}

bool writeObj(const ObjWriteRequest& request, ObjWriteResult* result)
{
    const std::string& path = request.path;
    // Write beside the target and rename once: a cancelled or crashed run must not
    // leave a half-written OBJ that a caller can mistake for a result.  Same
    // directory, so the rename is atomic on every filesystem that matters.
    const std::string temporaryPath = path + ".tmp";
    ExportStream file(temporaryPath);
    if (file.failed()) {
        result->error = "failed to write " + displayPath(path);
        result->fileError = file.error();
        return false;
    }
    const bool wantVertex = request.uvMode != "corner";
    const bool wantCorner = request.uvMode == "corner" || request.uvMode == "hybrid";
    const bool hasVertexUvs = wantVertex && request.vertexUvs.size() == request.vertices.size() && !request.vertices.empty();
    const bool hasFaceUvs = wantCorner && request.faceUvs.size() == request.faces.size() && !request.faces.empty();
    const bool hasNormals = request.normals.size() == request.vertices.size() && !request.vertices.empty();
    // Per-corner normals are all or nothing, like the UV channel: a face whose
    // corner list does not line up falls back to the vertex channel.
    bool hasCornerNormals = request.faceCornerNormals.size() == request.faces.size()
        && !request.faces.empty();
    if (hasCornerNormals) {
        for (size_t f = 0; f < request.faces.size(); ++f) {
            if (request.faces[f].size() >= 3 && request.faceCornerNormals[f].size() != request.faces[f].size()) {
                hasCornerNormals = false;
                break;
            }
        }
    }
    const bool hasSmoothingGroups = request.faceSmoothingGroups.size() == request.faces.size()
        && !request.faces.empty();

    // Per face: keep the shared vertex UVs unless this face cannot be described by
    // them.  A face whose corners come from different charts of the cover would
    // stretch across the seam, so it alone takes per-corner UVs.
    const auto faceArea = [](std::span<const AutoRemesher::Vector2> source, std::span<const size_t> face) {
        double area = 0.0;
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t j = (i + 1) % face.size();
            area += source[face[i]].x() * source[face[j]].y()
                - source[face[j]].x() * source[face[i]].y();
        }
        return std::fabs(0.5 * area);
    };
    std::vector<char> cornerFace(request.faces.size(), 0);
    if (hasVertexUvs && hasFaceUvs) {
        // Compare the two channels face by face: they describe the same chart, so
        // their areas should agree.  When they do not, the vertex UVs are mixing
        // charts and only the per-corner ones keep that face honest.
        for (size_t f = 0; f < request.faces.size(); ++f) {
            const auto& face = request.faces[f];
            if (face.size() < 3 || request.faceUvs[f].size() != face.size())
                continue;
            std::vector<size_t> local(face.size());
            for (size_t i = 0; i < local.size(); ++i)
                local[i] = i;
            const double vertexArea = faceArea(request.vertexUvs, face);
            const double cornerArea = faceArea(request.faceUvs[f], local);
            cornerFace[f] = 1;
            if (vertexArea > 0.0 && cornerArea > 0.0) {
                const double ratio = vertexArea / cornerArea;
                if (ratio > 0.5 && ratio < 2.0)
                    cornerFace[f] = 0;
            }
        }
    }

    // Corner UVs are appended after the vertex ones; remember where each face starts.
    std::vector<size_t> cornerBase(request.faces.size(), 0);
    bool anyCorner = false;
    size_t cornerCursor = hasVertexUvs ? request.vertices.size() : 0;
    for (size_t f = 0; f < request.faces.size(); ++f) {
        const auto& face = request.faces[f];
        if (face.size() < 3)
            continue;
        const bool wantCorner = hasFaceUvs && request.faceUvs[f].size() == face.size()
            && (!hasVertexUvs || cornerFace[f]);
        if (!wantCorner)
            continue;
        cornerBase[f] = cornerCursor;
        cornerCursor += face.size();
        anyCorner = true;
    }
    // Per-corner vn indices are appended after any per-vertex vn table; the
    // base of each face lets the face line reference its own corner block.
    std::vector<size_t> cornerNormalBase(request.faces.size(), 0);
    size_t cornerNormalCursor = 0;
    if (hasCornerNormals) {
        for (size_t f = 0; f < request.faces.size(); ++f) {
            const auto& face = request.faces[f];
            if (face.size() < 3)
                continue;
            cornerNormalBase[f] = cornerNormalCursor;
            cornerNormalCursor += face.size();
        }
    }

    size_t writeCounter = 0;
    const auto checkWriteCancelled = [&]() -> bool {
        if ((++writeCounter & 0x3fffu) == 0 && g_interrupted.load(std::memory_order_relaxed)) {
            const ExportFileError writeError = file.error();
            file.close();
            std::remove(temporaryPath.c_str());
            if (writeError.stage == ExportFileStage::WriteTemp) {
                result->fileError = writeError;
                result->error = "failed to write " + displayPath(path);
            } else {
                result->error = "interrupted";
            }
            return true;
        }
        return false;
    };
    file.print("# AutoRemesher %s\n", AR_VERSION);
    if (!request.mtlLib.empty()) {
        const std::string mtlLibName(request.mtlLib);
        file.print("mtllib %s\n", mtlLibName.c_str());
    }
    for (const auto& vertex : request.vertices) {
        if (checkWriteCancelled())
            return false;
        file.print("v %.17g %.17g %.17g\n", vertex.x(), vertex.y(), vertex.z());
    }
    if (hasVertexUvs) {
        for (const auto& uv : request.vertexUvs) {
            if (checkWriteCancelled())
                return false;
            file.print("vt %.17g %.17g\n", uv.x(), uv.y());
        }
    }
    if (anyCorner) {
        for (size_t f = 0; f < request.faces.size(); ++f) {
            if (checkWriteCancelled())
                return false;
            const auto& face = request.faces[f];
            if (face.size() < 3)
                continue;
            const bool wantCorner = hasFaceUvs && request.faceUvs[f].size() == face.size()
                && (!hasVertexUvs || cornerFace[f]);
            if (!wantCorner)
                continue;
            for (const auto& uv : request.faceUvs[f])
                file.print("vt %.17g %.17g\n", uv.x(), uv.y());
        }
    }
    if (hasCornerNormals) {
        for (size_t f = 0; f < request.faces.size(); ++f) {
            if (checkWriteCancelled())
                return false;
            if (request.faces[f].size() < 3)
                continue;
            for (const auto& normal : request.faceCornerNormals[f]) {
                file.print("vn %.17g %.17g %.17g\n", normal.x(), normal.y(), normal.z());
            }
        }
    } else if (hasNormals) {
        for (const auto& normal : request.normals) {
            if (checkWriteCancelled())
                return false;
            file.print("vn %.17g %.17g %.17g\n", normal.x(), normal.y(), normal.z());
        }
    }

    size_t vertexModeFaces = 0;
    size_t cornerModeFaces = 0;
    const bool hasMaterials = request.faceMaterialIds.size() == request.faces.size()
        && !request.materialNames.empty();
    // The group channel is its own namespace and its own lines: `g` names a face
    // group, `usemtl` names a material, and a file may carry both.  The arrays are
    // per face, so a partition that does not line up with the face list is not
    // written - a group id pointing at another mesh's face is worse than no group.
    const bool hasGroups = request.faceGroupIds.size() == request.faces.size()
        && !request.groupNames.empty();
    int lastMaterialId = -2;
    int lastGroupId = -2;
    int lastSmoothingGroup = -2;
    for (size_t f = 0; f < request.faces.size(); ++f) {
        if (checkWriteCancelled())
            return false;
        const auto& face = request.faces[f];
        if (face.size() < 3)
            continue;
        if (hasGroups) {
            const int groupId = request.faceGroupIds[f];
            if (groupId != lastGroupId) {
                if (groupId >= 0 && static_cast<size_t>(groupId) < request.groupNames.size())
                    file.print("g %s\n", request.groupNames[static_cast<size_t>(groupId)].c_str());
                lastGroupId = groupId;
            }
        }
        if (hasMaterials) {
            const int matId = request.faceMaterialIds[f];
            if (matId != lastMaterialId) {
                if (matId >= 0 && static_cast<size_t>(matId) < request.materialNames.size())
                    file.print("usemtl %s\n", request.materialNames[static_cast<size_t>(matId)].c_str());
                lastMaterialId = matId;
            }
        }
        if (hasSmoothingGroups) {
            const int smoothingGroup = request.faceSmoothingGroups[f];
            if (smoothingGroup != lastSmoothingGroup) {
                if (smoothingGroup > 0)
                    file.print("s %d\n", smoothingGroup);
                else
                    file.write("s off\n", sizeof("s off\n") - 1);
                lastSmoothingGroup = smoothingGroup;
            }
        }
        const bool wantCorner = hasFaceUvs && request.faceUvs[f].size() == face.size()
            && (!hasVertexUvs || cornerFace[f]);
        if (wantCorner)
            ++cornerModeFaces;
        else if (hasVertexUvs)
            ++vertexModeFaces;
        file.put('f');
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t vertexIndex = face[corner] + 1;
            const size_t normalIndex = hasCornerNormals ? cornerNormalBase[f] + corner + 1 : vertexIndex;
            const bool writeNormal = hasCornerNormals || hasNormals;
            if (wantCorner) {
                const size_t uvIndex = cornerBase[f] + corner + 1;
                if (writeNormal)
                    file.print(" %zu/%zu/%zu", vertexIndex, uvIndex, normalIndex);
                else
                    file.print(" %zu/%zu", vertexIndex, uvIndex);
            } else if (hasVertexUvs) {
                if (writeNormal)
                    file.print(" %zu/%zu/%zu", vertexIndex, vertexIndex, normalIndex);
                else
                    file.print(" %zu/%zu", vertexIndex, vertexIndex);
            } else if (writeNormal) {
                file.print(" %zu//%zu", vertexIndex, normalIndex);
            } else {
                file.print(" %zu", vertexIndex);
            }
        }
        file.put('\n');
    }

    if (cornerModeFaces > 0 && vertexModeFaces > 0)
        result->uvMode = "hybrid";
    else if (cornerModeFaces > 0)
        result->uvMode = "corner";
    else if (vertexModeFaces > 0)
        result->uvMode = "vertex";
    result->writtenUvs = cornerCursor;
    file.close();
    if (file.failed()) {
        result->fileError = file.error();
        std::remove(temporaryPath.c_str());
        const char* prefix = result->fileError.stage == ExportFileStage::WriteTemp
            ? "failed to write "
            : "failed to flush ";
        result->error = prefix + displayPath(path);
        return false;
    }
    // The rename is what makes the result appear: until this line the caller's
    // path does not exist, so a cancel in the middle leaves nothing to pick up.
    errno = 0;
    if (!replaceFile(temporaryPath, path)) {
        result->fileError = { ExportFileStage::ReplaceOutput, errno };
        std::remove(temporaryPath.c_str());
        result->error = "failed to move the written mesh onto " + displayPath(path);
        return false;
    }
    return true;
}

OutputNormalizationStats computeOutputNormalization(
    std::span<const AutoRemesher::Vector3> vertices,
    std::string_view upAxis,
    double normalizeScale,
    std::string_view pivot)
{
    OutputNormalizationStats stats;
    if (vertices.empty() || (upAxis == "keep" && normalizeScale <= 0.0 && pivot == "keep"))
        return stats;

    // 1. Axis rotation R (determinant +1, preserves right-handed winding).
    std::array<double, 9> rot = {
        1.0,
        0.0,
        0.0,
        0.0,
        1.0,
        0.0,
        0.0,
        0.0,
        1.0,
    };
    if (upAxis == "z") {
        // Y-up -> Z-up: (x, y, z) -> (x, -z, y)
        rot = {
            1.0,
            0.0,
            0.0,
            0.0,
            0.0,
            -1.0,
            0.0,
            1.0,
            0.0,
        };
    } else if (upAxis == "y") {
        // Z-up -> Y-up: (x, y, z) -> (x, z, -y)
        rot = {
            1.0,
            0.0,
            0.0,
            0.0,
            0.0,
            1.0,
            0.0,
            -1.0,
            0.0,
        };
    }

    auto applyRot = [&rot](const AutoRemesher::Vector3& v) {
        return AutoRemesher::Vector3(
            rot[0] * v.x() + rot[1] * v.y() + rot[2] * v.z(),
            rot[3] * v.x() + rot[4] * v.y() + rot[5] * v.z(),
            rot[6] * v.x() + rot[7] * v.y() + rot[8] * v.z());
    };

    AutoRemesher::Vector3 mn = applyRot(vertices[0]);
    AutoRemesher::Vector3 mx = mn;
    for (size_t i = 1; i < vertices.size(); ++i) {
        const AutoRemesher::Vector3 p = applyRot(vertices[i]);
        for (int k = 0; k < 3; ++k) {
            mn[k] = std::min(mn[k], p[k]);
            mx[k] = std::max(mx[k], p[k]);
        }
    }

    // 2. Uniform scale s so max bbox extent equals normalizeScale.
    double scale = 1.0;
    if (normalizeScale > 0.0) {
        const double maxExtent = std::max(mx.x() - mn.x(), std::max(mx.y() - mn.y(), mx.z() - mn.z()));
        if (maxExtent > 1e-12)
            scale = normalizeScale / maxExtent;
    }
    const AutoRemesher::Vector3 smn = mn * scale;
    const AutoRemesher::Vector3 smx = mx * scale;

    // 3. Pivot translation t in the rotated+scaled frame.
    AutoRemesher::Vector3 trans(0.0, 0.0, 0.0);
    if (pivot == "center") {
        const AutoRemesher::Vector3 c = (smn + smx) * 0.5;
        trans = AutoRemesher::Vector3(-c.x(), -c.y(), -c.z());
    } else if (pivot == "bottom-center") {
        const double cx = 0.5 * (smn.x() + smx.x());
        const double cy = 0.5 * (smn.y() + smx.y());
        const double cz = 0.5 * (smn.z() + smx.z());
        if (upAxis == "z")
            trans = AutoRemesher::Vector3(-cx, -cy, -smn.z());
        else
            trans = AutoRemesher::Vector3(-cx, -smn.y(), -cz);
    }

    stats.applied = true;
    stats.rotation = rot;
    stats.matrix = {
        rot[0] * scale,
        rot[1] * scale,
        rot[2] * scale,
        trans.x(),
        rot[3] * scale,
        rot[4] * scale,
        rot[5] * scale,
        trans.y(),
        rot[6] * scale,
        rot[7] * scale,
        rot[8] * scale,
        trans.z(),
        0.0,
        0.0,
        0.0,
        1.0,
    };
    return stats;
}

void rotateNormals(std::vector<AutoRemesher::Vector3>* normals,
    const std::array<double, 9>& r)
{
    if (nullptr == normals)
        return;
    for (AutoRemesher::Vector3& n : *normals) {
        const double x = n.x();
        const double y = n.y();
        const double z = n.z();
        n.setX(r[0] * x + r[1] * y + r[2] * z);
        n.setY(r[3] * x + r[4] * y + r[5] * z);
        n.setZ(r[6] * x + r[7] * y + r[8] * z);
    }
}

std::string defaultOutputPath(const std::string& input)
{
    const std::filesystem::path inputPath(input);
    std::string extension = inputPath.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    // A .glb input is a scene: defaulting it to a .obj would strip the scene the
    // run is supposed to preserve.  Every other extension keeps the historical
    // _remeshed.obj name.
    const bool glbInput = extension == ".glb";
    std::filesystem::path stemPath = inputPath;
    stemPath.replace_extension();
    return stemPath.string() + (glbInput ? "_remeshed.glb" : "_remeshed.obj");
}

namespace {

    bool extractJsonArray(const std::string& json, const std::string& key, size_t startFrom, std::string* arrayText)
    {
        const size_t keyPos = json.find("\"" + key + "\"", startFrom);
        if (keyPos == std::string::npos)
            return false;
        const size_t open = json.find('[', keyPos);
        if (open == std::string::npos)
            return false;
        int depth = 0;
        bool inStr = false;
        for (size_t i = open; i < json.size(); ++i) {
            const char c = json[i];
            if (c == '"' && (i == 0 || json[i - 1] != '\\'))
                inStr = !inStr;
            if (inStr)
                continue;
            if (c == '[')
                ++depth;
            else if (c == ']' && --depth == 0) {
                *arrayText = json.substr(open, i - open + 1);
                return true;
            }
        }
        return false;
    }

    std::vector<std::string> splitJsonObjects(const std::string& arrayText)
    {
        std::vector<std::string> objs;
        int depth = 0;
        bool inStr = false;
        size_t start = std::string::npos;
        for (size_t i = 0; i < arrayText.size(); ++i) {
            const char c = arrayText[i];
            if (c == '"' && (i == 0 || arrayText[i - 1] != '\\'))
                inStr = !inStr;
            if (inStr)
                continue;
            if (c == '{') {
                if (depth == 0)
                    start = i;
                ++depth;
            } else if (c == '}' && --depth == 0 && start != std::string::npos) {
                objs.push_back(arrayText.substr(start, i - start + 1));
                start = std::string::npos;
            }
        }
        return objs;
    }

    bool jsonIntField(const std::string& obj, const std::string& key, int* value)
    {
        const size_t p = obj.find("\"" + key + "\"");
        if (p == std::string::npos)
            return false;
        const size_t colon = obj.find(':', p);
        if (colon == std::string::npos)
            return false;
        char* end = nullptr;
        const long v = strtol(obj.c_str() + colon + 1, &end, 10);
        if (end == obj.c_str() + colon + 1)
            return false;
        *value = static_cast<int>(v);
        return true;
    }

    std::vector<double> jsonNumberArray(const std::string& obj, const std::string& key)
    {
        std::vector<double> out;
        std::string arr;
        if (!extractJsonArray(obj, key, 0, &arr))
            return out;
        const char* cur = arr.c_str() + 1;
        while (*cur) {
            while (*cur && (*cur == ' ' || *cur == ',' || *cur == '\t' || *cur == '\n' || *cur == '\r'))
                ++cur;
            if (*cur == ']' || *cur == '\0')
                break;
            char* end = nullptr;
            const double v = strtod(cur, &end);
            if (end == cur)
                break;
            out.push_back(v);
            cur = end;
        }
        return out;
    }

    bool loadSkinningFromGlb(const std::vector<uint8_t>& bytes,
        size_t expectedVertices,
        AutoRemesher::SkinningData* out,
        std::string* error)
    {
        if (bytes.size() < 20 || readLe32(bytes.data()) != 0x46546C67u) {
            *error = "invalid GLB header";
            return false;
        }
        size_t offset = 12;
        std::string json;
        const uint8_t* binData = nullptr;
        size_t binSize = 0;
        while (offset + 8 <= bytes.size()) {
            const uint32_t len = readLe32(bytes.data() + offset);
            const uint32_t type = readLe32(bytes.data() + offset + 4);
            offset += 8;
            if (offset + len > bytes.size())
                break;
            if (type == 0x4E4F534Au)
                json.assign(reinterpret_cast<const char*>(bytes.data() + offset), len);
            else if (type == 0x004E4942u) {
                binData = bytes.data() + offset;
                binSize = len;
            }
            offset += len;
        }
        if (json.empty() || nullptr == binData) {
            *error = "GLB missing JSON or BIN chunk";
            return false;
        }
        int jointsAcc = -1, weightsAcc = -1;
        if (!jsonIntField(json, "JOINTS_0", &jointsAcc) || !jsonIntField(json, "WEIGHTS_0", &weightsAcc)) {
            *error = "GLB mesh has no JOINTS_0 / WEIGHTS_0 skin attributes";
            return false;
        }
        std::string accArr, bvArr, skinsArr, nodesArr;
        if (!extractJsonArray(json, "accessors", 0, &accArr) || !extractJsonArray(json, "bufferViews", 0, &bvArr)) {
            *error = "GLB missing accessors or bufferViews";
            return false;
        }
        const auto accessors = splitJsonObjects(accArr);
        const auto bufferViews = splitJsonObjects(bvArr);
        if (jointsAcc < 0 || static_cast<size_t>(jointsAcc) >= accessors.size()
            || weightsAcc < 0 || static_cast<size_t>(weightsAcc) >= accessors.size()) {
            *error = "GLB skin accessor index out of range";
            return false;
        }
        int jBv = -1, jComp = 0, jCount = 0, jOff = 0;
        int wBv = -1, wComp = 0, wCount = 0, wOff = 0;
        jsonIntField(accessors[jointsAcc], "bufferView", &jBv);
        jsonIntField(accessors[jointsAcc], "componentType", &jComp);
        jsonIntField(accessors[jointsAcc], "count", &jCount);
        jsonIntField(accessors[jointsAcc], "byteOffset", &jOff);
        jsonIntField(accessors[weightsAcc], "bufferView", &wBv);
        jsonIntField(accessors[weightsAcc], "componentType", &wComp);
        jsonIntField(accessors[weightsAcc], "count", &wCount);
        jsonIntField(accessors[weightsAcc], "byteOffset", &wOff);
        if (static_cast<size_t>(jCount) != expectedVertices || static_cast<size_t>(wCount) != expectedVertices
            || jBv < 0 || static_cast<size_t>(jBv) >= bufferViews.size()
            || wBv < 0 || static_cast<size_t>(wBv) >= bufferViews.size()) {
            *error = "GLB skin vertex count does not match input OBJ";
            return false;
        }
        int jBvOff = 0, jStride = 0, wBvOff = 0, wStride = 0;
        jsonIntField(bufferViews[jBv], "byteOffset", &jBvOff);
        jsonIntField(bufferViews[jBv], "byteStride", &jStride);
        jsonIntField(bufferViews[wBv], "byteOffset", &wBvOff);
        jsonIntField(bufferViews[wBv], "byteStride", &wStride);
        const size_t jElemSize = (jComp == 5121) ? 4 : 8;
        const size_t wElemSize = (wComp == 5126) ? 16 : ((wComp == 5121) ? 4 : 8);
        if (jStride <= 0)
            jStride = static_cast<int>(jElemSize);
        if (wStride <= 0)
            wStride = static_cast<int>(wElemSize);
        const size_t jBase = static_cast<size_t>(jBvOff + jOff);
        const size_t wBase = static_cast<size_t>(wBvOff + wOff);
        if (jBase + expectedVertices * jStride > binSize || wBase + expectedVertices * wStride > binSize) {
            *error = "GLB skin bufferView out of bounds";
            return false;
        }

        int maxJoint = 0;
        out->vertexJoints.assign(expectedVertices, std::array<int, 4> { -1, -1, -1, -1 });
        out->vertexWeights.assign(expectedVertices, std::array<double, 4> { 0.0, 0.0, 0.0, 0.0 });
        for (size_t v = 0; v < expectedVertices; ++v) {
            const uint8_t* jp = binData + jBase + v * jStride;
            const uint8_t* wp = binData + wBase + v * wStride;
            for (int s = 0; s < 4; ++s) {
                const int j = (jComp == 5121) ? static_cast<int>(jp[s]) : static_cast<int>(readLe16(jp + 2 * s));
                double w = 0.0;
                if (wComp == 5126)
                    w = static_cast<double>(readLeFloat(wp + 4 * s));
                else if (wComp == 5121)
                    w = static_cast<double>(wp[s]) / 255.0;
                else
                    w = static_cast<double>(readLe16(wp + 2 * s)) / 65535.0;
                out->vertexJoints[v][s] = j;
                out->vertexWeights[v][s] = w;
                maxJoint = std::max(maxJoint, j);
            }
        }

        std::vector<double> skinJoints;
        if (extractJsonArray(json, "skins", 0, &skinsArr)) {
            const auto skins = splitJsonObjects(skinsArr);
            if (!skins.empty())
                skinJoints = jsonNumberArray(skins[0], "joints");
        }
        const size_t jointCount = std::max(static_cast<size_t>(maxJoint + 1), skinJoints.size());
        out->boneDirections.assign(jointCount, AutoRemesher::Vector3(0, 1, 0));
        out->jointNames.assign(jointCount, std::string());
        out->jointPositions.assign(jointCount, AutoRemesher::Vector3(0, 0, 0));
        if (!skinJoints.empty()) {
            JsonValue doc;
            std::string jsonErr;
            if (parseJson(json, &doc, &jsonErr)) {
                std::vector<int> skinJointNodes;
                skinJointNodes.reserve(skinJoints.size());
                for (const double j : skinJoints)
                    skinJointNodes.push_back(static_cast<int>(j));
                populateGltfBoneDirections(doc, skinJointNodes, out);
                if (out->boneDirections.size() < jointCount)
                    out->boneDirections.resize(jointCount, AutoRemesher::Vector3(0, 1, 0));
                if (out->jointNames.size() < jointCount)
                    out->jointNames.resize(jointCount);
                if (out->jointPositions.size() < jointCount)
                    out->jointPositions.resize(jointCount, AutoRemesher::Vector3(0, 0, 0));
            }
        }
        return true;
    }

} // namespace

bool loadSkinningFile(const std::string& path,
    size_t expectedVertices,
    AutoRemesher::SkinningData* out,
    std::string* error)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        *error = "failed to open skin map " + displayPath(path);
        return false;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (bytes.size() >= 4 && readLe32(bytes.data()) == 0x46546C67u)
        return loadSkinningFromGlb(bytes, expectedVertices, out, error);

    std::istringstream text(std::string(bytes.begin(), bytes.end()));
    out->boneDirections.clear();
    out->vertexJoints.assign(expectedVertices, std::array<int, 4> { -1, -1, -1, -1 });
    out->vertexWeights.assign(expectedVertices, std::array<double, 4> { 0.0, 0.0, 0.0, 0.0 });

    std::string line;
    size_t weightRows = 0;
    while (std::getline(text, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream row(line);
        char tag = 0;
        if (!(row >> tag))
            continue;
        if (tag == 'b') {
            size_t j = 0;
            double dx = 0.0, dy = 0.0, dz = 0.0;
            if (!(row >> j >> dx >> dy >> dz)) {
                *error = "invalid bone line in " + displayPath(path);
                return false;
            }
            if (j >= out->boneDirections.size())
                out->boneDirections.resize(j + 1, AutoRemesher::Vector3(0, 1, 0));
            const AutoRemesher::Vector3 d(dx, dy, dz);
            if (d.lengthSquared() > 1e-12)
                out->boneDirections[j] = d.normalized();
        } else if (tag == 'w') {
            size_t v = 0;
            if (!(row >> v) || v >= expectedVertices) {
                *error = "vertex index out of range in " + displayPath(path);
                return false;
            }
            int s = 0;
            int j = -1;
            double w = 0.0;
            while (s < 4 && (row >> j >> w)) {
                out->vertexJoints[v][s] = j;
                out->vertexWeights[v][s] = w;
                ++s;
            }
            ++weightRows;
        }
    }
    if (out->boneDirections.empty() || 0 == weightRows) {
        *error = "skin map missing bone or weight entries: " + displayPath(path);
        return false;
    }
    return true;
}

} // namespace cli
