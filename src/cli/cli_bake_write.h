/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#ifndef AUTO_REMESHER_CLI_BAKE_WRITE_H
#define AUTO_REMESHER_CLI_BAKE_WRITE_H

// The two write-back halves of a bake run: the .mtl sidecar that points an OBJ at
// the baked PNGs, and the JSON block the result carries.  Both are pure functions
// of what the bake produced, which is why they sit apart from cli_bake_extra.cpp -
// that file is the channel loop, and a change to the material-file format should
// not be a change to the channel loop.

#include "cli_bake_extra.h"
#include "cli_json.h"
#include "cli_options.h"

#include <map>
#include <string>
#include <vector>

namespace cli {

// The raster follows ascending V.  glTF reads PNG rows in that order; OBJ's
// bottom-origin V requires the reverse.  Either destination can be omitted.
bool encodeBakeAtlasPng(ImageRgba image, std::vector<uint8_t>* gltfPng,
    std::vector<uint8_t>* objPng, std::string* error);

// Write <objStem>.mtl with newmtl/map_Kd/map_Bump (and map_Ka/map_Pr/map_Pm for
// ORM, disp / # map_id for standalone channels) from the baked files.
bool writeBakeMtl(const std::string& objStem,
    const std::vector<std::string>& materialNames,
    const std::map<int, std::string>& baseColorFiles,
    const std::map<int, std::string>& normalFiles,
    std::string* error,
    const std::map<int, std::string>* ormFiles = nullptr,
    const std::map<int, std::string>* heightFiles = nullptr,
    const std::map<int, std::string>* idFiles = nullptr,
    const std::map<int, std::string>* aoFiles = nullptr,
    const std::map<int, std::string>* curvatureFiles = nullptr,
    const std::map<int, std::string>* thicknessFiles = nullptr,
    const std::map<int, std::string>* bentNormalFiles = nullptr);

// The bake block the single-mesh result carries - the three fields the contract
// (docs/cli-contract.json, json.bake) pins.  Reverting a wider block to this shape
// is deliberate: #33 aligns the multi-mesh result to the single-mesh one, not the
// other way round.
JsonValue bakeStatsJson(const Options& options, const BakeStats& stats);

// The multi-mesh block: the same three fields plus what only a node walk can
// report - how many meshes baked, how many texels went out, and whether the
// run-wide budget stopped it.  Built from bakeStatsJson so the shared fields are
// spelled once.
JsonValue bakeRunStatsJson(const Options& options, const BakeStats& stats);

} // namespace cli

#endif // AUTO_REMESHER_CLI_BAKE_WRITE_H
