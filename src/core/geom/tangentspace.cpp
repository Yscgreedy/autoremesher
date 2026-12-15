#include <AutoRemesher/TangentSpace>

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

namespace AutoRemesher {

namespace {

    struct Key {
        size_t vertex = 0;
        long long u = 0;
        long long v = 0;
        // Split normals make two corners of one (vertex, uv) pair different
        // frames; including the normal in the key keeps them apart.  In the
        // per-vertex mode the normal is identical for every corner of a vertex,
        // so the grouping is unchanged.
        long long nx = 0;
        long long ny = 0;
        long long nz = 0;
        // Two corners that share a UV can still want opposite tangents - a mirrored
        // seam is exactly that case - so handedness belongs to the identity of an
        // accumulated tangent, not just to the value attached after averaging.
        int handednessSign = 1;
        bool operator<(const Key& other) const
        {
            if (vertex != other.vertex)
                return vertex < other.vertex;
            if (u != other.u)
                return u < other.u;
            if (v != other.v)
                return v < other.v;
            if (nx != other.nx)
                return nx < other.nx;
            if (ny != other.ny)
                return ny < other.ny;
            if (nz != other.nz)
                return nz < other.nz;
            return handednessSign < other.handednessSign;
        }
    };

    long long quantize(double value)
    {
        return static_cast<long long>(std::llround(value * 1000000.0));
    }

    Vector3 orthogonalize(const Vector3& tangent, const Vector3& normal)
    {
        Vector3 result = tangent - normal * Vector3::dotProduct(tangent, normal);
        if (result.lengthSquared() < 1e-24) {
            const Vector3 axis = std::fabs(normal.x()) < 0.9 ? Vector3(1.0, 0.0, 0.0) : Vector3(0.0, 1.0, 0.0);
            result = Vector3::crossProduct(normal, axis);
        }
        if (result.lengthSquared() < 1e-24)
            return Vector3(1.0, 0.0, 0.0);
        return result.normalized();
    }

}

std::vector<std::vector<UvTangent>> TangentSpace::computeFaceCorners(
    const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<Vector2>>& faceUvs,
    const std::vector<Vector2>& vertexUvs,
    const std::vector<Vector3>& vertexNormals,
    const std::vector<std::vector<Vector3>>* faceCornerNormals)
{
    std::vector<std::vector<UvTangent>> result(faces.size());
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        result[faceIndex].resize(faces[faceIndex].size());
        for (UvTangent& tangent : result[faceIndex])
            tangent = UvTangent { Vector3(1.0, 0.0, 0.0), 1.0 };
    }
    if (vertices.empty() || faces.empty())
        return result;

    // Per face corner handedness signs, filled in pass 1 so that pass 2 can look up
    // the same key its own corner contributed to.  Zero means "never accumulated".
    std::vector<std::vector<int>> cornerSign(faces.size());
    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex)
        cornerSign[faceIndex].assign(faces[faceIndex].size(), 0);

    struct Accumulated {
        Vector3 tangent;
        double handedness = 0.0;
        size_t count = 0;
    };
    std::map<Key, Accumulated> accumulated;

    const auto normalOf = [&](size_t faceIndex, size_t cornerIndex, size_t vertex, const Vector3& fallback) {
        if (nullptr != faceCornerNormals && faceIndex < faceCornerNormals->size()
            && cornerIndex < faceCornerNormals->at(faceIndex).size()) {
            const Vector3& cornerNormal = faceCornerNormals->at(faceIndex)[cornerIndex];
            if (cornerNormal.lengthSquared() > 1e-24)
                return cornerNormal.normalized();
        }
        if (vertex < vertexNormals.size() && vertexNormals[vertex].lengthSquared() > 1e-24)
            return vertexNormals[vertex].normalized();
        return fallback.lengthSquared() > 1e-24 ? fallback.normalized() : Vector3(0.0, 0.0, 1.0);
    };

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        if (face.size() < 3)
            continue;
        const bool cornerUvs = faceIndex < faceUvs.size() && faceUvs[faceIndex].size() == face.size();
        for (size_t corner = 1; corner + 1 < face.size(); ++corner) {
            const size_t triangle[3] = { face[0], face[corner], face[corner + 1] };
            if (triangle[0] >= vertices.size() || triangle[1] >= vertices.size() || triangle[2] >= vertices.size())
                continue;
            Vector2 uv[3];
            bool haveUv = true;
            for (int k = 0; k < 3; ++k) {
                const size_t vertex = triangle[k];
                if (cornerUvs) {
                    uv[k] = faceUvs[faceIndex][k == 0 ? 0 : corner + static_cast<size_t>(k) - 1];
                } else if (vertex < vertexUvs.size()) {
                    uv[k] = vertexUvs[vertex];
                } else {
                    haveUv = false;
                    break;
                }
            }
            if (!haveUv)
                continue;
            const Vector3& p0 = vertices[triangle[0]];
            const Vector3& p1 = vertices[triangle[1]];
            const Vector3& p2 = vertices[triangle[2]];
            const Vector3 edge1 = p1 - p0;
            const Vector3 edge2 = p2 - p0;
            const Vector3 faceNormal = Vector3::crossProduct(edge1, edge2);
            const double du1 = uv[1].x() - uv[0].x();
            const double dv1 = uv[1].y() - uv[0].y();
            const double du2 = uv[2].x() - uv[0].x();
            const double dv2 = uv[2].y() - uv[0].y();
            const double determinant = du1 * dv2 - du2 * dv1;
            Vector3 tangent;
            Vector3 bitangent;
            if (std::fabs(determinant) > 1e-20) {
                const double inverse = 1.0 / determinant;
                tangent = (edge1 * dv2 - edge2 * dv1) * inverse;
                bitangent = (edge2 * du1 - edge1 * du2) * inverse;
            } else {
                tangent = edge1.lengthSquared() > 1e-24 ? edge1
                                                        : (edge2.lengthSquared() > 1e-24 ? edge2 : Vector3(1.0, 0.0, 0.0));
                bitangent = Vector3(0.0, 0.0, 0.0);
            }
            for (int k = 0; k < 3; ++k) {
                const size_t vertex = triangle[k];
                const size_t cornerIndex = k == 0 ? 0 : corner + static_cast<size_t>(k) - 1;
                const Vector3 normal = normalOf(faceIndex, cornerIndex, vertex, faceNormal);
                const Vector3 orthonormal = orthogonalize(tangent, normal);
                double handedness = 1.0;
                if (bitangent.lengthSquared() > 1e-24) {
                    const Vector3 expected = Vector3::crossProduct(normal, orthonormal);
                    if (Vector3::dotProduct(expected, bitangent) < 0.0)
                        handedness = -1.0;
                }
                const int sign = handedness < 0.0 ? -1 : 1;
                Key key;
                key.vertex = vertex;
                key.u = quantize(cornerUvs ? uv[k].x() : (vertex < vertexUvs.size() ? vertexUvs[vertex].x() : 0.0));
                key.v = quantize(cornerUvs ? uv[k].y() : (vertex < vertexUvs.size() ? vertexUvs[vertex].y() : 0.0));
                key.nx = quantize(normal.x());
                key.ny = quantize(normal.y());
                key.nz = quantize(normal.z());
                key.handednessSign = sign;
                cornerSign[faceIndex][k == 0 ? 0 : corner + static_cast<size_t>(k) - 1] = sign;
                Accumulated& entry = accumulated[key];
                entry.tangent = entry.tangent + orthonormal;
                entry.handedness += handedness;
                ++entry.count;
            }
        }
    }

    for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::vector<size_t>& face = faces[faceIndex];
        const bool cornerUvs = faceIndex < faceUvs.size() && faceUvs[faceIndex].size() == face.size();
        for (size_t corner = 0; corner < face.size(); ++corner) {
            const size_t vertex = face[corner];
            const Vector3 normal = normalOf(faceIndex, corner, vertex, Vector3(0.0, 0.0, 1.0));
            const int sign = cornerSign[faceIndex][corner];
            if (0 == sign)
                continue;
            Key key;
            key.vertex = vertex;
            const Vector2 uv = cornerUvs ? faceUvs[faceIndex][corner]
                                         : (vertex < vertexUvs.size() ? vertexUvs[vertex] : Vector2(0.0, 0.0));
            key.u = quantize(uv.x());
            key.v = quantize(uv.y());
            key.nx = quantize(normal.x());
            key.ny = quantize(normal.y());
            key.nz = quantize(normal.z());
            key.handednessSign = sign;
            const auto found = accumulated.find(key);
            if (found == accumulated.end())
                continue;
            const Vector3 tangent = orthogonalize(found->second.tangent, normal);
            result[faceIndex][corner] = UvTangent { tangent, found->second.handedness < 0.0 ? -1.0 : 1.0 };
        }
    }
    return result;
}

} // namespace AutoRemesher
