#include "cli_internal.h"

#include <cstdio>

namespace cli {

bool writeSkinSidecar(const std::string& path,
    const std::vector<std::array<int, 4>>& joints,
    const std::vector<std::array<double, 4>>& weights,
    std::string* error)
{
    if (joints.empty() || joints.size() != weights.size()) {
        *error = "no transferred skin to write";
        return false;
    }
    const std::string temporaryPath = path + ".tmp";
    FILE* file = fopen(temporaryPath.c_str(), "wb");
    if (nullptr == file) {
        *error = "failed to write " + displayPath(path);
        return false;
    }
    fprintf(file, "# AutoRemesher output skin: %zu vertices, up to four influences each\n",
        joints.size());
    fprintf(file, "# this sidecar describes the remeshed mesh; it is not a --skin-map input\n");
    fprintf(file, "# w <vertex> <joint> <weight> ...\n");
    bool ok = true;
    for (size_t vertex = 0; vertex < joints.size() && ok; ++vertex) {
        if (fprintf(file, "w %zu", vertex) < 0)
            ok = false;
        for (int slot = 0; slot < 4 && ok; ++slot) {
            const int joint = joints[vertex][static_cast<size_t>(slot)];
            const double weight = weights[vertex][static_cast<size_t>(slot)];
            if (joint < 0 || !(weight > 0.0))
                continue;
            if (fprintf(file, " %d %.9g", joint, weight) < 0)
                ok = false;
        }
        if (ok && fputc('\n', file) == EOF)
            ok = false;
    }
    if (0 != ferror(file))
        ok = false;
    fclose(file);
    if (!ok) {
        *error = "failed to write " + displayPath(path);
        remove(temporaryPath.c_str());
        return false;
    }
    if (!replaceFile(temporaryPath, path)) {
        *error = "failed to replace " + displayPath(path);
        return false;
    }
    return true;
}

} // namespace cli
