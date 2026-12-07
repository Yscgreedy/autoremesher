/*
 * AutoRemesher headless CLI - diagnostic heatmap sidecars (#107).
 *
 * A numeric report answers "how far is the mesh from the input, on average".  It
 * cannot answer "which part of it is", which is the question a modeller asks
 * first when p95 is off.  This module turns the three per-vertex quality numbers
 * the core already measures into something a viewer can show, and writes them
 * beside the result without touching it:
 *
 *   <stem>_diag_<layer>.glb   the remeshed mesh with the heatmap baked into
 *                             COLOR_0, for a DCC that can open glTF
 *   <stem>_diag.json          per-vertex values, the normalisation window, the
 *                             percentile marks and the palette stops, for the Go
 *                             GUI (which colours the OBJ it already loads)
 *
 * Why two artifacts and not one: COLOR_0 is the interchange format every DCC
 * understands, and the JSON is the one a browser can consume without a glTF
 * parser.  They carry the same numbers, so a discrepancy between what the GUI
 * shows and what the DCC shows is a bug in one reader, not a difference in data.
 *
 * Neither file is ever the delivered asset: --export-diagnostic writes them
 * next to the OBJ/GLB and the main output's bytes are unaffected (verified by
 * sha256 in the PR).  With the flag off, nothing here runs at all.
 */
#ifndef AUTO_REMESHER_CLI_DIAGNOSTIC_H
#define AUTO_REMESHER_CLI_DIAGNOSTIC_H

#include <AutoRemesher/DiagnosticHeatmap>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>

#include "cli_json.h"
#include "cli_options.h"

#include <string>
#include <vector>

namespace cli {

// One exported layer: the heatmap it was built from, and the sidecar mesh that
// carries its colours.
struct DiagnosticLayerOutput {
    AutoRemesher::DiagnosticHeatmap heatmap;
    // Empty when the sidecar mesh could not be written (nothing to measure, or
    // the writer refused); diagnosticBlockJson() then reports the layer with
    // glb absent instead of pointing at a file that does not exist.
    std::string glbPath;
};

// Everything one run exported.  Order is fixed (deviation, uv-stretch, valence)
// so the JSON and the report block read the same twice.
struct DiagnosticExport {
    AutoRemesher::DiagnosticPalette palette = AutoRemesher::DiagnosticPalette::Viridis;
    std::vector<DiagnosticLayerOutput> layers;
    std::string jsonPath;
    bool anyMeasured = false;
};

// The layers --export-diagnostic asked for, in the fixed order above.  An empty
// result means the switch is off (or "none"): the caller then does nothing,
// which is what keeps a default run byte-identical.
std::vector<AutoRemesher::DiagnosticLayer> diagnosticLayersOf(const Options& options);

// Measures every requested layer against the mesh as it will be written.
//
// Called before output normalization rather than after: the deviation block in
// the result event is measured inside the pipeline against the input as handed
// in, and a heatmap measured after --normalize-scale would quote distances in a
// scaled space, i.e. a different number for the same mesh.  The values are
// per-vertex and normalization only moves vertices, never reorders them, so the
// sidecar written later is still aligned by index.
DiagnosticExport measureDiagnosticLayers(const Options& options,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<std::vector<AutoRemesher::Vector2>>& faceUvs,
    const std::vector<AutoRemesher::Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces);

// Writes the sidecars for a measured export.  outputPath names the result file;
// the sidecars are that path with a _diag suffix, in the same directory, so a
// consumer finds them without being told.  Returns false only when the JSON
// could not be written - a missing GLB is reported per layer, because a DCC
// preview failing is not a reason to lose the GUI's numbers.
bool writeDiagnosticSidecars(const Options& options,
    DiagnosticExport* export_,
    const std::string& outputPath,
    const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    std::string* error);

// The "diagnostic" block of the result event.  Only emitted when the switch is
// on, so a default run's report is unchanged.
JsonValue diagnosticBlockJson(const DiagnosticExport& export_);

} // namespace cli

#endif
