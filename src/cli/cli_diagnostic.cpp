/*
 * AutoRemesher headless CLI - diagnostic heatmap sidecars (#107).
 *
 * See cli_diagnostic.h for what is written and why two artifacts.  This file is
 * the writer: it measures the layers the core exposes, turns them into COLOR_0
 * for a preview glTF and into a compact JSON for the GUI, and never touches the
 * delivered output.
 */

#include "cli_diagnostic.h"

#include "cli_gltf_scene.h"
#include "cli_mesh_io.h"
#include "cli_report.h"

#include <AutoRemesher/DiagnosticHeatmap>
#include <AutoRemesher/Vector3>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>

namespace cli {

namespace {

    // How many entries a layer's hotspot list carries.  A heatmap already shows
    // "where"; the list exists so a caller without a viewer can act on it (select
    // the vertex in a DCC, or feed the coordinate to a fix-up pass), and past a
    // few hundred rows nobody reads it.  Valence is capped separately because its
    // entries are discrete defects rather than samples of a distribution.
    constexpr size_t kDistributionHotspots = 32;
    constexpr size_t kValenceHotspots = 512;

    const char* layerUnits(AutoRemesher::DiagnosticLayer layer)
    {
        switch (layer) {
        case AutoRemesher::DiagnosticLayer::Deviation:
            // Model units, the same ones the result event's deviation block uses.
            return "model";
        case AutoRemesher::DiagnosticLayer::UvStretch:
            // A ratio (UV length over 3D length), so it has no unit and is
            // comparable between meshes only through its own percentiles.
            return "ratio";
        case AutoRemesher::DiagnosticLayer::Valence:
            return "count";
        }
        return "model";
    }

    // A hotspot is one place a reviewer should look: the vertex, the value that
    // made it stand out, and where it is in space.  The position is what makes it
    // usable without the mesh in hand.
    struct Hotspot {
        size_t vertex = 0;
        double value = 0.0;
        AutoRemesher::Vector3 position;
    };

    std::vector<Hotspot> collectHotspots(const AutoRemesher::DiagnosticHeatmap& heatmap,
        const std::vector<AutoRemesher::Vector3>& vertices)
    {
        std::vector<Hotspot> candidates;
        candidates.reserve(heatmap.values.size());
        for (size_t index = 0; index < heatmap.values.size(); ++index) {
            const double value = heatmap.values[index];
            if (!std::isfinite(value))
                continue;
            if (AutoRemesher::DiagnosticLayer::Valence == heatmap.layer) {
                // A valence-4 vertex is the healthy case, so it is not a hotspot.
                // The heatmap still colours it (a continuous bar over the whole
                // range is what makes a pole visible in context); the list is the
                // defect list, and it would be meaningless with 19,000 rows.
                if (4.0 == value)
                    continue;
            } else if (!(value > heatmap.p95)) {
                // Above the window's own top: the part the gradient hides.  This is
                // the same population the p95 label tells a reader to look past.
                continue;
            }
            Hotspot hotspot;
            hotspot.vertex = index;
            hotspot.value = value;
            if (index < vertices.size())
                hotspot.position = vertices[index];
            candidates.push_back(hotspot);
        }
        // Worst first, then by vertex for a stable order when two values tie: a
        // report whose row order depends on the sort's internals is not quotable.
        std::sort(candidates.begin(), candidates.end(), [](const Hotspot& first, const Hotspot& second) {
            if (first.value != second.value)
                return first.value > second.value;
            return first.vertex < second.vertex;
        });
        const size_t limit = AutoRemesher::DiagnosticLayer::Valence == heatmap.layer
            ? kValenceHotspots
            : kDistributionHotspots;
        if (candidates.size() > limit)
            candidates.resize(limit);
        return candidates;
    }

    JsonValue buildWindowJson(const AutoRemesher::DiagnosticHeatmap& heatmap)
    {
        JsonValue out = JsonValue::makeObject();
        out.set("low", JsonValue::makeFixed(heatmap.low, 6));
        out.set("high", JsonValue::makeFixed(heatmap.high, 6));
        out.set("p05", JsonValue::makeFixed(heatmap.p05, 6));
        out.set("p50", JsonValue::makeFixed(heatmap.p50, 6));
        out.set("p95", JsonValue::makeFixed(heatmap.p95, 6));
        out.set("max", JsonValue::makeFixed(heatmap.max, 6));
        out.set("uniform", JsonValue::makeBool(heatmap.uniform));
        return out;
    }

    // The palette stops, as 0..1 triples, so a consumer draws the same ramp the
    // COLOR_0 and the numbers came from without shipping a copy of the table.
    JsonValue buildPaletteStops(AutoRemesher::DiagnosticPalette palette)
    {
        JsonValue out = JsonValue::makeArray();
        for (int step = 0; step <= 32; ++step) {
            const std::array<double, 3> color = AutoRemesher::diagnosticPaletteColor(palette, step / 32.0);
            JsonValue triple = JsonValue::makeArray();
            triple.push(JsonValue::makeFixed(color[0], 4));
            triple.push(JsonValue::makeFixed(color[1], 4));
            triple.push(JsonValue::makeFixed(color[2], 4));
            out.push(std::move(triple));
        }
        return out;
    }

    std::string sidecarStem(const std::string& outputPath)
    {
        std::filesystem::path path(outputPath);
        const std::string stem = path.stem().string();
        const std::string suffix = stem.empty() ? std::string("diag") : (stem + "_diag");
        path.replace_filename(suffix);
        return path.string();
    }

} // namespace

std::vector<AutoRemesher::DiagnosticLayer> diagnosticLayersOf(const Options& options)
{
    std::vector<AutoRemesher::DiagnosticLayer> layers;
    const std::string& spec = options.exportDiagnostic;
    if (spec.empty() || spec == "none")
        return layers;
    if (spec == "deviation") {
        layers.push_back(AutoRemesher::DiagnosticLayer::Deviation);
    } else if (spec == "uv-stretch") {
        layers.push_back(AutoRemesher::DiagnosticLayer::UvStretch);
    } else if (spec == "valence") {
        layers.push_back(AutoRemesher::DiagnosticLayer::Valence);
    } else if (spec == "all") {
        // Fixed order, not the enumeration's: the report and the JSON list the
        // same layers in the same order on every run, so a diff of two reports is
        // a diff of the numbers.
        layers.push_back(AutoRemesher::DiagnosticLayer::Deviation);
        layers.push_back(AutoRemesher::DiagnosticLayer::UvStretch);
        layers.push_back(AutoRemesher::DiagnosticLayer::Valence);
    }
    return layers;
}

DiagnosticExport measureDiagnosticLayers(const Options& options,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::vector<AutoRemesher::Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces)
{
    DiagnosticExport export_;
    export_.palette = options.paletteEnum();
    for (const AutoRemesher::DiagnosticLayer layer : diagnosticLayersOf(options)) {
        DiagnosticLayerOutput output;
        output.heatmap = AutoRemesher::buildDiagnosticHeatmap(layer, export_.palette,
            vertices, faces, faceUvs, referenceVertices, referenceFaces);
        if (!output.heatmap.empty() && output.heatmap.measured > 0)
            export_.anyMeasured = true;
        export_.layers.push_back(std::move(output));
    }
    return export_;
}

bool writeDiagnosticSidecars(const Options& options,
    DiagnosticExport* export_,
    const std::string& outputPath,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    std::string* error)
{
    if (nullptr == export_ || export_->layers.empty())
        return true;
    const std::string stem = sidecarStem(outputPath);

    // The per-layer preview mesh: the delivered geometry with the heatmap in
    // COLOR_0.  Written through the same glTF writer the result uses, so the
    // vertex order a viewer sees is the one the OBJ/GLB carries and a colour can
    // be matched to a vertex by index without a second mapping table.
    const std::vector<AutoRemesher::Vector3> normals = computeVertexNormals(vertices, faces);
    for (DiagnosticLayerOutput& layer : export_->layers) {
        if (layer.heatmap.empty() || layer.heatmap.measured == 0)
            continue;
        const std::vector<std::array<double, 3>> colors = AutoRemesher::diagnosticRamp(layer.heatmap);
        std::vector<std::array<float, 4>> vertexColors(vertices.size(), { 0.42f, 0.44f, 0.47f, 1.0f });
        for (size_t index = 0; index < vertexColors.size() && index < colors.size(); ++index) {
            const std::array<double, 3>& color = colors[index];
            vertexColors[index] = { static_cast<float>(color[0]), static_cast<float>(color[1]),
                static_cast<float>(color[2]), 1.0f };
        }
        GltfScene scene;
        makeEmptyGltfScene(&scene);
        GltfMeshOutput mesh;
        mesh.vertices = &vertices;
        mesh.faces = &faces;
        mesh.normals = normals.empty() ? nullptr : &normals;
        // No UV channel: the sidecar exists to show colour, and carrying the
        // delivered layout would double the file for something a viewer does not
        // use here.
        mesh.uvMode = "none";
        mesh.vertexColors = &vertexColors;
        mesh.vertexColorComponents = 4;
        const std::string path = stem + "_" + AutoRemesher::diagnosticLayerName(layer.heatmap.layer) + ".glb";
        std::string writeError;
        if (!writeGltfScene(path, &scene, mesh, &writeError)) {
            // A preview that cannot be written is not a failed run: the result
            // file is already on disk and the numbers still travel in the JSON.
            // Record it on the layer (so the report says which one is missing)
            // and keep going.
            layer.glbPath.clear();
            if (error != nullptr && error->empty())
                *error = writeError;
            continue;
        }
        layer.glbPath = path;
    }

    JsonValue doc = JsonValue::makeObject();
    doc.set("type", JsonValue::makeString("diagnostic"));
    doc.set("palette", JsonValue::makeString(AutoRemesher::diagnosticPaletteName(export_->palette)));
    doc.set("vertices", JsonValue::makeUInt(vertices.size()));
    doc.set("stops", buildPaletteStops(export_->palette));
    JsonValue layersArr = JsonValue::makeArray();
    for (const DiagnosticLayerOutput& layer : export_->layers) {
        const AutoRemesher::DiagnosticHeatmap& heatmap = layer.heatmap;
        JsonValue layerObj = JsonValue::makeObject();
        layerObj.set("name", JsonValue::makeString(AutoRemesher::diagnosticLayerName(heatmap.layer)));
        layerObj.set("units", JsonValue::makeString(layerUnits(heatmap.layer)));
        layerObj.set("count", JsonValue::makeUInt(heatmap.values.size()));
        layerObj.set("measured", JsonValue::makeUInt(heatmap.measured));
        layerObj.set("skipped", JsonValue::makeUInt(heatmap.skipped));
        layerObj.set("window", buildWindowJson(heatmap));
        layerObj.set("glb", JsonValue::makeString(layer.glbPath));
        JsonValue valuesArr = JsonValue::makeArray();
        valuesArr.items.reserve(heatmap.values.size());
        for (const double value : heatmap.values) {
            // null rather than a number for an entry the layer could not
            // measure: JSON has no NaN, and writing 0 there would paint a vertex
            // the measurement never reached.
            valuesArr.push(JsonValue::makeFixed(value, 6));
        }
        layerObj.set("values", std::move(valuesArr));
        JsonValue hotspotsArr = JsonValue::makeArray();
        const std::vector<Hotspot> hotspots = collectHotspots(heatmap, vertices);
        for (const Hotspot& hs : hotspots) {
            JsonValue hsObj = JsonValue::makeObject();
            hsObj.set("vertex", JsonValue::makeUInt(hs.vertex));
            hsObj.set("value", JsonValue::makeFixed(hs.value, 6));
            JsonValue posArr = JsonValue::makeArray();
            posArr.push(JsonValue::makeFixed(hs.position.x(), 6));
            posArr.push(JsonValue::makeFixed(hs.position.y(), 6));
            posArr.push(JsonValue::makeFixed(hs.position.z(), 6));
            hsObj.set("position", std::move(posArr));
            hotspotsArr.push(std::move(hsObj));
        }
        layerObj.set("hotspots", std::move(hotspotsArr));
        layersArr.push(std::move(layerObj));
    }
    doc.set("layers", std::move(layersArr));

    const std::string jsonPath = stem + ".json";
    const std::string temporaryPath = jsonPath + ".tmp";
    FILE* file = fopen(temporaryPath.c_str(), "wb");
    if (nullptr == file) {
        if (error != nullptr)
            *error = "failed to write " + displayPath(jsonPath);
        return false;
    }
    const std::string text = dumpJson(doc);
    const bool wroteAll = fwrite(text.data(), 1, text.size(), file) == text.size();
    const bool closed = 0 == fclose(file);
    if (!wroteAll || !closed) {
        remove(temporaryPath.c_str());
        if (error != nullptr)
            *error = "failed to write " + displayPath(jsonPath);
        return false;
    }
    if (!replaceFile(temporaryPath, jsonPath)) {
        if (error != nullptr)
            *error = "failed to replace " + displayPath(jsonPath);
        return false;
    }
    export_->jsonPath = jsonPath;
    return true;
}

JsonValue diagnosticBlockJson(const DiagnosticExport& export_)
{
    JsonValue out = JsonValue::makeObject();
    out.set("palette", JsonValue::makeString(AutoRemesher::diagnosticPaletteName(export_.palette)));
    out.set("json", JsonValue::makeString(export_.jsonPath));
    JsonValue layersArr = JsonValue::makeArray();
    for (const DiagnosticLayerOutput& layer : export_.layers) {
        const AutoRemesher::DiagnosticHeatmap& heatmap = layer.heatmap;
        JsonValue item = JsonValue::makeObject();
        item.set("name", JsonValue::makeString(AutoRemesher::diagnosticLayerName(heatmap.layer)));
        item.set("units", JsonValue::makeString(layerUnits(heatmap.layer)));
        item.set("measured", JsonValue::makeUInt(heatmap.measured));
        item.set("skipped", JsonValue::makeUInt(heatmap.skipped));
        item.set("p50", JsonValue::makeFixed(heatmap.p50, 6));
        item.set("p95", JsonValue::makeFixed(heatmap.p95, 6));
        item.set("max", JsonValue::makeFixed(heatmap.max, 6));
        item.set("uniform", JsonValue::makeBool(heatmap.uniform));
        item.set("glb", JsonValue::makeString(layer.glbPath));
        layersArr.push(std::move(item));
    }
    out.set("layers", std::move(layersArr));
    return out;
}

} // namespace cli
