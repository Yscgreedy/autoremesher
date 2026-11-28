#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <core/base/logging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifndef AR_VERSION
#define AR_VERSION "1.3.0"
#endif

// TBB 2017 (the vendored copy) has tbb::task_scheduler_init; oneAPI TBB removed it
// in favour of global_control.  Pick whichever header the toolchain provides.
#if defined(__has_include)
#if __has_include(<tbb/task_scheduler_init.h>)
#include <tbb/task_scheduler_init.h>
#define AR_TBB_LEGACY_INIT 1
#elif __has_include(<oneapi/tbb/global_control.h>)
#include <oneapi/tbb/global_control.h>
#elif __has_include(<tbb/global_control.h>)
#include <tbb/global_control.h>
#endif
#else
#include <tbb/task_scheduler_init.h>
#define AR_TBB_LEGACY_INIT 1
#endif

#include "cli_internal.h"

namespace cli {

bool loadObj(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* triangles,
    std::string* error,
    std::vector<AutoRemesher::Vector3>* vertexColors,
    std::vector<int>* faceMaterialIds,
    std::vector<std::string>* materialNames,
    size_t* droppedCorners,
    size_t* skippedFacesOut,
    std::vector<int>* faceGroupIds,
    std::vector<std::string>* groupNames,
    size_t* materialGroupCount,
    size_t* objectGroupCount)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        *error = "failed to open " + displayPath(path);
        return false;
    }
    if (nullptr != vertexColors)
        vertexColors->clear();
    if (nullptr != faceMaterialIds)
        faceMaterialIds->clear();
    if (nullptr != materialNames)
        materialNames->clear();
    if (nullptr != faceGroupIds)
        faceGroupIds->clear();
    if (nullptr != groupNames)
        groupNames->clear();
    // The two name tables are built unconditionally: the counts are part of the
    // --check-only report even when the caller asked for no per-face channel, and
    // the hint about --material-boundaries needs to know a material existed.
    std::vector<std::string> materialTable;
    std::vector<std::string> groupTable;
    int currentMaterialId = -1;
    int currentGroupId = -1;
    const auto nameOf = [](const std::string& line, size_t offset) {
        size_t start = offset;
        while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
            ++start;
        size_t end = line.size();
        while (end > start && (line[end - 1] == ' ' || line[end - 1] == '\t'))
            --end;
        return line.substr(start, end - start);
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
    size_t droppedCornersCount = 0;
    while (std::getline(stream, line)) {
        ++lineNumber;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() < 2)
            continue;
        if (line.compare(0, 7, "usemtl ") == 0) {
            currentMaterialId = idOf(nameOf(line, 7), &materialTable);
            continue;
        }
        // `g` and `o` share one namespace on purpose: both name a face group, and an
        // exporter is free to use either.  They never touch materialTable, so
        // --material-boundaries cannot mistake a group for a material.
        if (line.compare(0, 2, "g ") == 0 || line.compare(0, 2, "o ") == 0) {
            currentGroupId = idOf(nameOf(line, 2), &groupTable);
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
                vertices->push_back(AutoRemesher::Vector3(coordinates[0], coordinates[1], coordinates[2]));
                if (nullptr != vertexColors) {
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
                        vertexColors->push_back(AutoRemesher::Vector3(1.0, 1.0, 1.0));
                    } else {
                        if (rgb[0] > 1.0001 || rgb[1] > 1.0001 || rgb[2] > 1.0001) {
                            rgb[0] /= 255.0;
                            rgb[1] /= 255.0;
                            rgb[2] /= 255.0;
                        }
                        vertexColors->push_back(AutoRemesher::Vector3(
                            std::max(0.0, std::min(1.0, rgb[0])),
                            std::max(0.0, std::min(1.0, rgb[1])),
                            std::max(0.0, std::min(1.0, rgb[2]))));
                    }
                }
            }
        } else if (line[0] == 'f' && (line[1] == ' ' || line[1] == '\t')) {
            const size_t vertexCount = vertices->size();
            std::vector<size_t> face;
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
                // Skip the texture / normal suffixes and the rest of the token.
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
            }
            if (face.size() >= 3) {
                for (size_t i = 2; i < face.size(); ++i) {
                    triangles->push_back({ face[0], face[i - 1], face[i] });
                    if (nullptr != faceMaterialIds)
                        faceMaterialIds->push_back(currentMaterialId);
                    if (nullptr != faceGroupIds)
                        faceGroupIds->push_back(currentGroupId);
                }
            } else {
                ++skippedFaces;
            }
        }
    }
    if (nullptr != droppedCorners)
        *droppedCorners = droppedCornersCount;
    if (nullptr != skippedFacesOut)
        *skippedFacesOut = skippedFaces;
    // The tables are only handed out when the caller asked for the channel; the
    // counts are always reported, because they describe the file, not the request.
    if (nullptr != materialGroupCount)
        *materialGroupCount = materialTable.size();
    if (nullptr != objectGroupCount)
        *objectGroupCount = groupTable.size();
    if (nullptr != materialNames)
        *materialNames = std::move(materialTable);
    if (nullptr != groupNames)
        *groupNames = std::move(groupTable);
    if (vertices->empty() || triangles->empty()) {
        std::ostringstream message;
        message << "no triangle geometry in " << displayPath(path);
        if (skippedFaces)
            message << " (" << skippedFaces << " degenerate faces skipped)";
        if (droppedCornersCount)
            message << " (" << droppedCornersCount << " face corners named a missing vertex)";
        *error = message.str();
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
    return true;
}

std::vector<double> vertexColorsToDensityWeights(const std::vector<AutoRemesher::Vector3>& colors)
{
    std::vector<double> weights;
    weights.reserve(colors.size());
    for (const auto& c : colors) {
        const double t = std::max(-1.0, std::min(1.0, c.x() - 0.5 * (c.y() + c.z())));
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
        weights->push_back(std::max(0.25, std::min(4.0, val)));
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
GeometryExtent measureGeometry(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& triangles)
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
UnitGuess resolveUnit(const std::string& hint, double diagonal)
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
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces)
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

bool writeObj(const std::string& path,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<AutoRemesher::Vector2>& vertexUvs,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::vector<AutoRemesher::Vector3>& normals,
    const std::string& mode,
    std::string* uvMode,
    size_t* writtenUvs,
    std::string* error,
    const std::vector<int>* faceMaterialIds,
    const std::vector<std::string>* materialNames,
    const std::vector<int>* faceGroupIds,
    const std::vector<std::string>* groupNames)
{
    // Write beside the target and rename once: a cancelled or crashed run must not
    // leave a half-written OBJ that a caller can mistake for a result.  Same
    // directory, so the rename is atomic on every filesystem that matters.
    const std::string temporaryPath = path + ".tmp";
    FILE* file = fopen(temporaryPath.c_str(), "wb");
    if (nullptr == file) {
        *error = "failed to write " + displayPath(path);
        return false;
    }
    const bool wantVertex = mode != "corner";
    const bool wantCorner = mode == "corner" || mode == "hybrid";
    const bool hasVertexUvs = wantVertex && vertexUvs.size() == vertices.size() && !vertices.empty();
    const bool hasFaceUvs = wantCorner && faceUvs.size() == faces.size() && !faces.empty();
    const bool hasNormals = normals.size() == vertices.size() && !vertices.empty();

    // Per face: keep the shared vertex UVs unless this face cannot be described by
    // them.  A face whose corners come from different charts of the cover would
    // stretch across the seam, so it alone takes per-corner UVs.
    const auto faceArea = [](const std::vector<AutoRemesher::Vector2>& source, const std::vector<size_t>& face) {
        double area = 0.0;
        for (size_t i = 0; i < face.size(); ++i) {
            const size_t j = (i + 1) % face.size();
            area += source[face[i]].x() * source[face[j]].y()
                - source[face[j]].x() * source[face[i]].y();
        }
        return std::fabs(0.5 * area);
    };
    std::vector<char> cornerFace(faces.size(), 0);
    if (hasVertexUvs && hasFaceUvs) {
        // Compare the two channels face by face: they describe the same chart, so
        // their areas should agree.  When they do not, the vertex UVs are mixing
        // charts and only the per-corner ones keep that face honest.
        for (size_t f = 0; f < faces.size(); ++f) {
            const auto& face = faces[f];
            if (face.size() < 3 || faceUvs[f].size() != face.size())
                continue;
            std::vector<size_t> local(face.size());
            for (size_t i = 0; i < local.size(); ++i)
                local[i] = i;
            const double vertexArea = faceArea(vertexUvs, face);
            const double cornerArea = faceArea(faceUvs[f], local);
            cornerFace[f] = 1;
            if (vertexArea > 0.0 && cornerArea > 0.0) {
                const double ratio = vertexArea / cornerArea;
                if (ratio > 0.5 && ratio < 2.0)
                    cornerFace[f] = 0;
            }
        }
    }

    // Corner UVs are appended after the vertex ones; remember where each face starts.
    std::vector<size_t> cornerBase(faces.size(), 0);
    bool anyCorner = false;
    size_t cornerCursor = hasVertexUvs ? vertices.size() : 0;
    for (size_t f = 0; f < faces.size(); ++f) {
        const auto& face = faces[f];
        if (face.size() < 3)
            continue;
        const bool wantCorner = hasFaceUvs && faceUvs[f].size() == face.size()
            && (!hasVertexUvs || cornerFace[f]);
        if (!wantCorner)
            continue;
        cornerBase[f] = cornerCursor;
        cornerCursor += face.size();
        anyCorner = true;
    }

    fprintf(file, "# AutoRemesher %s\n", AR_VERSION);
    for (const auto& vertex : vertices)
        fprintf(file, "v %.17g %.17g %.17g\n", vertex.x(), vertex.y(), vertex.z());
    if (hasVertexUvs) {
        for (const auto& uv : vertexUvs)
            fprintf(file, "vt %.17g %.17g\n", uv.x(), uv.y());
    }
    if (anyCorner) {
        for (size_t f = 0; f < faces.size(); ++f) {
            const auto& face = faces[f];
            if (face.size() < 3)
                continue;
            const bool wantCorner = hasFaceUvs && faceUvs[f].size() == face.size()
                && (!hasVertexUvs || cornerFace[f]);
            if (!wantCorner)
                continue;
            for (const auto& uv : faceUvs[f])
                fprintf(file, "vt %.17g %.17g\n", uv.x(), uv.y());
        }
    }
    if (hasNormals) {
        for (const auto& normal : normals)
            fprintf(file, "vn %.17g %.17g %.17g\n", normal.x(), normal.y(), normal.z());
    }

    size_t vertexModeFaces = 0;
    size_t cornerModeFaces = 0;
    const bool hasMaterials = nullptr != faceMaterialIds && nullptr != materialNames
        && faceMaterialIds->size() == faces.size() && !materialNames->empty();
    // The group channel is its own namespace and its own lines: `g` names a face
    // group, `usemtl` names a material, and a file may carry both.  The arrays are
    // per face, so a partition that does not line up with the face list is not
    // written - a group id pointing at another mesh's face is worse than no group.
    const bool hasGroups = nullptr != faceGroupIds && nullptr != groupNames
        && faceGroupIds->size() == faces.size() && !groupNames->empty();
    int lastMaterialId = -2;
    int lastGroupId = -2;
    for (size_t f = 0; f < faces.size(); ++f) {
        const auto& face = faces[f];
        if (face.size() < 3)
            continue;
        if (hasGroups) {
            const int groupId = (*faceGroupIds)[f];
            if (groupId != lastGroupId) {
                if (groupId >= 0 && static_cast<size_t>(groupId) < groupNames->size())
                    fprintf(file, "g %s\n", (*groupNames)[static_cast<size_t>(groupId)].c_str());
                lastGroupId = groupId;
            }
        }
        if (hasMaterials) {
            const int matId = (*faceMaterialIds)[f];
            if (matId != lastMaterialId) {
                if (matId >= 0 && static_cast<size_t>(matId) < materialNames->size())
                    fprintf(file, "usemtl %s\n", (*materialNames)[static_cast<size_t>(matId)].c_str());
                lastMaterialId = matId;
            }
        }
        const bool wantCorner = hasFaceUvs && faceUvs[f].size() == face.size()
            && (!hasVertexUvs || cornerFace[f]);
        if (wantCorner)
            ++cornerModeFaces;
        else if (hasVertexUvs)
            ++vertexModeFaces;
        fputc('f', file);
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t vertexIndex = face[corner] + 1;
            if (wantCorner) {
                const size_t uvIndex = cornerBase[f] + corner + 1;
                if (hasNormals)
                    fprintf(file, " %zu/%zu/%zu", vertexIndex, uvIndex, vertexIndex);
                else
                    fprintf(file, " %zu/%zu", vertexIndex, uvIndex);
            } else if (hasVertexUvs) {
                if (hasNormals)
                    fprintf(file, " %zu/%zu/%zu", vertexIndex, vertexIndex, vertexIndex);
                else
                    fprintf(file, " %zu/%zu", vertexIndex, vertexIndex);
            } else if (hasNormals) {
                fprintf(file, " %zu//%zu", vertexIndex, vertexIndex);
            } else {
                fprintf(file, " %zu", vertexIndex);
            }
        }
        fputc('\n', file);
    }

    if (nullptr != uvMode) {
        if (cornerModeFaces > 0 && vertexModeFaces > 0)
            *uvMode = "hybrid";
        else if (cornerModeFaces > 0)
            *uvMode = "corner";
        else if (vertexModeFaces > 0)
            *uvMode = "vertex";
        else
            *uvMode = "none";
    }
    if (nullptr != writtenUvs)
        *writtenUvs = cornerCursor;
    const bool closed = 0 == fclose(file);
    if (!closed) {
        std::remove(temporaryPath.c_str());
        *error = "failed to flush " + displayPath(path);
        return false;
    }
    // The rename is what makes the result appear: until this line the caller's
    // path does not exist, so a cancel in the middle leaves nothing to pick up.
    if (!replaceFile(temporaryPath, path)) {
        std::remove(temporaryPath.c_str());
        *error = "failed to move the written mesh onto " + displayPath(path);
        return false;
    }
    return true;
}

std::string defaultOutputPath(const std::string& input)
{
    const size_t slash = input.find_last_of("/\\");
    const size_t dot = input.find_last_of('.');
    const bool hasExtension = dot != std::string::npos && (slash == std::string::npos || dot > slash);
    if (!hasExtension)
        return input + "_remeshed.obj";
    return input.substr(0, dot) + "_remeshed.obj";
}

// ---- GLB ------------------------------------------------------------------
//
// glTF 2.0 has no quad primitive: mode 4 is TRIANGLES and that is the whole list.
// So a "quad glb" cannot mean "a glb a stock importer shows as quads" - no such
// file exists.  What it can mean, and what this writer produces, is:
//
// - the surface as a standard TRIANGLES primitive, so every loader (Blender
//   included) shows the same geometry the OBJ holds;
// - the exact polygon list in the mesh extras: AR_quads carries one accessor of
//   per-face corner counts and one of concatenated corner indices, over the same
//   vertex array the primitives use.  A quad-aware reader rebuilds the faces
//   losslessly - same face list, same corner order, no triangulation - and a
//   consumer pipeline can do that in a dozen lines instead of re-importing the
//   OBJ.  See docs/cli-protocol.md for the snippet.
//
// Vertices are expanded per face corner, which is what makes the vt channel exact:
// the OBJ carries one vt per corner and glTF has one UV per vertex, so the corner
// list is the only faithful encoding of it.

std::string glbJsonNumber(double value)
{
    std::ostringstream out;
    out.precision(9);
    out << value;
    return out.str();
}

bool writeGlb(const std::string& path,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<AutoRemesher::Vector2>& vertexUvs,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::vector<AutoRemesher::Vector3>& normals,
    const std::string& mode,
    std::string* uvMode,
    size_t* writtenUvs,
    std::string* error)
{
    const bool wantVertex = mode != "corner";
    const bool wantCorner = mode == "corner" || mode == "hybrid";
    const bool hasVertexUvs = wantVertex && vertexUvs.size() == vertices.size() && !vertices.empty();
    const bool hasFaceUvs = wantCorner && faceUvs.size() == faces.size() && !faces.empty();
    const bool hasNormals = normals.size() == vertices.size() && !vertices.empty();

    std::vector<AutoRemesher::Vector3> positions;
    std::vector<AutoRemesher::Vector3> expandedNormals;
    std::vector<AutoRemesher::Vector2> uvs;
    std::vector<uint32_t> cornerIndices;
    std::vector<uint32_t> faceSizes;
    std::vector<uint32_t> triangleIndices;
    size_t cornerModeFaces = 0;
    size_t vertexModeFaces = 0;
    size_t quadFaces = 0;
    bool anyUv = false;

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.size() < 3)
            continue;
        const bool faceHasCornerUvs = hasFaceUvs && faceUvs[faceIndex].size() == face.size();
        if (faceHasCornerUvs)
            ++cornerModeFaces;
        else if (hasVertexUvs)
            ++vertexModeFaces;
        if (4 == face.size())
            ++quadFaces;

        const uint32_t base = (uint32_t)positions.size();
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t vertex = face[corner];
            if (vertex >= vertices.size()) {
                *error = "face corner out of range while writing glb";
                return false;
            }
            positions.push_back(vertices[vertex]);
            if (hasNormals)
                expandedNormals.push_back(normals[vertex]);
            AutoRemesher::Vector2 uv;
            if (faceHasCornerUvs) {
                uv = faceUvs[faceIndex][corner];
                anyUv = true;
            } else if (hasVertexUvs) {
                uv = vertexUvs[vertex];
                anyUv = true;
            }
            uvs.push_back(uv);
            cornerIndices.push_back(base + (uint32_t)corner);
        }
        faceSizes.push_back((uint32_t)face.size());
        // Fan triangulation (0, k, k + 1), the same split the OBJ importers and
        // our own quad metrics use, so the triangle view and the quad view
        // describe the same surface.
        for (size_t corner = 1; corner + 1 < face.size(); ++corner) {
            triangleIndices.push_back(base);
            triangleIndices.push_back(base + (uint32_t)corner);
            triangleIndices.push_back(base + (uint32_t)corner + 1);
        }
    }
    if (positions.empty()) {
        *error = "nothing to write to glb";
        return false;
    }

    std::vector<uint8_t> binary;
    std::vector<GlbAccessor> accessors;
    struct BufferViewPlan {
        size_t byteOffset = 0;
        size_t byteLength = 0;
        bool indices = false;
    };
    std::vector<BufferViewPlan> views;
    const auto padTo4 = [&binary]() {
        while (binary.size() % 4 != 0)
            binary.push_back(0);
    };
    const auto appendBytes = [&binary](const void* data, size_t bytes) {
        const uint8_t* start = (const uint8_t*)data;
        binary.insert(binary.end(), start, start + bytes);
    };
    const auto addVec3View = [&](const std::vector<AutoRemesher::Vector3>& source) {
        padTo4();
        BufferViewPlan view;
        view.byteOffset = binary.size();
        AutoRemesher::Vector3 minimum = source[0];
        AutoRemesher::Vector3 maximum = source[0];
        for (const AutoRemesher::Vector3& value : source) {
            const float packed[3] = { (float)value.x(), (float)value.y(), (float)value.z() };
            appendBytes(packed, sizeof(packed));
            for (int axis = 0; axis < 3; ++axis) {
                minimum[axis] = std::min(minimum[axis], value[axis]);
                maximum[axis] = std::max(maximum[axis], value[axis]);
            }
        }
        view.byteLength = binary.size() - view.byteOffset;
        views.push_back(view);
        GlbAccessor accessor;
        accessor.bufferView = views.size() - 1;
        accessor.type = "VEC3";
        accessor.count = source.size();
        accessor.hasMinMax = true;
        for (int axis = 0; axis < 3; ++axis) {
            accessor.minimum[axis] = minimum[axis];
            accessor.maximum[axis] = maximum[axis];
        }
        accessors.push_back(accessor);
    };
    const auto addUintView = [&](const std::vector<uint32_t>& source, const char* type,
                                 bool isIndices) {
        padTo4();
        BufferViewPlan view;
        view.byteOffset = binary.size();
        view.indices = isIndices;
        appendBytes(source.data(), source.size() * sizeof(uint32_t));
        view.byteLength = binary.size() - view.byteOffset;
        views.push_back(view);
        GlbAccessor accessor;
        accessor.bufferView = views.size() - 1;
        accessor.type = type;
        accessor.count = source.size();
        accessor.componentType = 5125; // UNSIGNED_INT
        accessors.push_back(accessor);
    };

    addVec3View(positions);
    const size_t positionIndex = 0;
    size_t nextAccessor = 1;
    size_t normalIndex = 0;
    if (hasNormals && expandedNormals.size() == positions.size()) {
        addVec3View(expandedNormals);
        normalIndex = nextAccessor++;
    }
    size_t uvIndex = 0;
    if (anyUv) {
        padTo4();
        BufferViewPlan view;
        view.byteOffset = binary.size();
        for (const AutoRemesher::Vector2& uv : uvs) {
            const float packed[2] = { (float)uv.x(), (float)uv.y() };
            appendBytes(packed, sizeof(packed));
        }
        view.byteLength = binary.size() - view.byteOffset;
        views.push_back(view);
        GlbAccessor accessor;
        accessor.bufferView = views.size() - 1;
        accessor.type = "VEC2";
        accessor.count = uvs.size();
        accessors.push_back(accessor);
        uvIndex = nextAccessor++;
    }
    addUintView(triangleIndices, "SCALAR", true);
    const size_t triangleIndex = nextAccessor++;
    addUintView(faceSizes, "SCALAR", false);
    const size_t faceSizeIndex = nextAccessor++;
    addUintView(cornerIndices, "SCALAR", false);
    const size_t faceCornerIndex = nextAccessor++;
    padTo4();

    std::ostringstream json;
    json.setf(std::ios::fixed);
    json << "{\"asset\":{\"version\":\"2.0\",\"generator\":\"AutoRemesher " << AR_VERSION << "+"
         << AR_GIT_DESCRIBE << "\"}"
         << ",\"scene\":0,\"scenes\":[{\"nodes\":[0]}]"
         << ",\"nodes\":[{\"mesh\":0,\"name\":\"autoremesher\"}]"
         << ",\"meshes\":[{\"name\":\"autoremesher\",\"primitives\":[{\"attributes\":{"
         << "\"POSITION\":" << positionIndex;
    if (normalIndex)
        json << ",\"NORMAL\":" << normalIndex;
    if (uvIndex)
        json << ",\"TEXCOORD_0\":" << uvIndex;
    json << "},\"indices\":" << triangleIndex << ",\"mode\":4}],\"extras\":{\"AR_quads\":{"
         << "\"note\":\"glTF primitives are triangles only; this block is the exact polygon list, "
         << "over the same corner-expanded vertices as POSITION\""
         << ",\"faces\":" << faceSizes.size()
         << ",\"quads\":" << quadFaces
         << ",\"faceSizesAccessor\":" << faceSizeIndex
         << ",\"faceCornersAccessor\":" << faceCornerIndex
         << ",\"triangles\":" << triangleIndices.size() / 3
         << "}}}]"
         << ",\"accessors\":[";
    for (size_t index = 0; index < accessors.size(); ++index) {
        const GlbAccessor& accessor = accessors[index];
        if (index > 0)
            json << ",";
        json << "{\"bufferView\":" << accessor.bufferView
             << ",\"componentType\":" << accessor.componentType
             << ",\"count\":" << accessor.count
             << ",\"type\":\"" << accessor.type << "\"";
        if (accessor.hasMinMax) {
            json << ",\"min\":[" << glbJsonNumber(accessor.minimum[0]) << ","
                 << glbJsonNumber(accessor.minimum[1]) << "," << glbJsonNumber(accessor.minimum[2])
                 << "],\"max\":[" << glbJsonNumber(accessor.maximum[0]) << ","
                 << glbJsonNumber(accessor.maximum[1]) << "," << glbJsonNumber(accessor.maximum[2])
                 << "]";
        }
        json << "}";
    }
    json << "],\"bufferViews\":[";
    for (size_t index = 0; index < views.size(); ++index) {
        if (index > 0)
            json << ",";
        json << "{\"buffer\":0,\"byteOffset\":" << views[index].byteOffset
             << ",\"byteLength\":" << views[index].byteLength
             << ",\"target\":" << (views[index].indices ? 34963 : 34962) << "}";
    }
    json << "],\"buffers\":[{\"byteLength\":" << binary.size() << "}]}";

    std::string jsonText = json.str();
    // JSON chunks are space padded to a four-byte boundary, the binary chunk is
    // zero padded: both are part of the container format, not cosmetic.
    while (jsonText.size() % 4 != 0)
        jsonText.push_back(' ');
    const size_t totalLength = 12 + 8 + jsonText.size() + 8 + binary.size();

    const std::string temporaryPath = path + ".tmp";
    FILE* file = fopen(temporaryPath.c_str(), "wb");
    if (nullptr == file) {
        *error = "failed to write " + displayPath(path);
        return false;
    }
    const auto putUint32 = [&file](uint32_t value) {
        uint8_t bytes[4] = { (uint8_t)(value & 0xff), (uint8_t)((value >> 8) & 0xff),
            (uint8_t)((value >> 16) & 0xff), (uint8_t)((value >> 24) & 0xff) };
        fwrite(bytes, 1, 4, file);
    };
    fwrite("glTF", 1, 4, file);
    putUint32(2);
    putUint32((uint32_t)totalLength);
    putUint32((uint32_t)jsonText.size());
    putUint32(0x4e4f534a); // "JSON"
    fwrite(jsonText.data(), 1, jsonText.size(), file);
    putUint32((uint32_t)binary.size());
    putUint32(0x004e4942); // "BIN\0"
    if (!binary.empty())
        fwrite(binary.data(), 1, binary.size(), file);
    const bool writeOk = (0 == ferror(file));
    fclose(file);
    if (!writeOk) {
        *error = "failed to write " + displayPath(path);
        remove(temporaryPath.c_str());
        return false;
    }
    if (!replaceFile(temporaryPath, path)) {
        *error = "failed to replace " + displayPath(path);
        return false;
    }

    if (nullptr != uvMode) {
        if (cornerModeFaces > 0 && vertexModeFaces > 0)
            *uvMode = "hybrid";
        else if (cornerModeFaces > 0)
            *uvMode = "corner";
        else if (vertexModeFaces > 0)
            *uvMode = "vertex";
        else
            *uvMode = "none";
    }
    if (nullptr != writtenUvs)
        *writtenUvs = anyUv ? positions.size() : 0;
    return true;
}

namespace {

    uint32_t readLe32(const uint8_t* p)
    {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }

    uint16_t readLe16(const uint8_t* p)
    {
        return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
    }

    float readLeFloat(const uint8_t* p)
    {
        uint32_t u = readLe32(p);
        float f = 0.0f;
        std::memcpy(&f, &u, sizeof(float));
        return f;
    }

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
        if (!skinJoints.empty() && extractJsonArray(json, "nodes", 0, &nodesArr)) {
            const auto nodes = splitJsonObjects(nodesArr);
            for (size_t k = 0; k < skinJoints.size(); ++k) {
                const size_t nodeIdx = static_cast<size_t>(skinJoints[k]);
                if (nodeIdx >= nodes.size())
                    continue;
                const auto children = jsonNumberArray(nodes[nodeIdx], "children");
                if (!children.empty()) {
                    const size_t childIdx = static_cast<size_t>(children[0]);
                    if (childIdx < nodes.size()) {
                        const auto tr = jsonNumberArray(nodes[childIdx], "translation");
                        if (tr.size() == 3) {
                            const AutoRemesher::Vector3 d(tr[0], tr[1], tr[2]);
                            if (d.lengthSquared() > 1e-12)
                                out->boneDirections[k] = d.normalized();
                        }
                    }
                }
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
