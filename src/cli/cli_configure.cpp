/*
 * AutoRemesher headless CLI - single AutoRemesher configuration entry (#59).
 *
 * Single-mesh (cli_run_stages.cpp), multi-mesh (cli_multi_mesh.cpp) and LOD
 * levels (cli_gltf_lod.cpp) all reach the core's setters through
 * configureRemesher(), supplying only the per-run overrides in RemeshRunConfig,
 * so a new knob cannot be wired into one path and dropped on the others.
 */
#include "cli_gltf_scene.h"
#include "cli_internal.h"
#include "cli_process_metrics.h"

#include <core/base/environment.h>

#include <cctype>
#include <string_view>

namespace cli {

namespace {

    std::string toLowerAscii(std::string_view s)
    {
        std::string out(s);
        for (char& ch : out)
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return out;
    }

    std::string_view trimAscii(std::string_view s)
    {
        size_t start = 0;
        while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
            ++start;
        size_t end = s.size();
        while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])))
            --end;
        return s.substr(start, end - start);
    }

    bool startsWithIgnoreCase(std::string_view text, std::string_view prefix)
    {
        if (text.size() < prefix.size())
            return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(text[i]))
                != std::tolower(static_cast<unsigned char>(prefix[i])))
                return false;
        }
        return true;
    }

    bool parseIntentValue(std::string_view s, AutoRemesher::UsageIntent* out)
    {
        if (s == "default") {
            *out = AutoRemesher::UsageIntent::Default;
            return true;
        }
        if (s == "static-detail") {
            *out = AutoRemesher::UsageIntent::StaticDetail;
            return true;
        }
        if (s == "rigged-deform") {
            *out = AutoRemesher::UsageIntent::RiggedDeform;
            return true;
        }
        if (s == "cloth-sim") {
            *out = AutoRemesher::UsageIntent::ClothSim;
            return true;
        }
        return false;
    }

    bool globMatch(std::string_view text, std::string_view pattern)
    {
        size_t ti = 0;
        size_t pi = 0;
        size_t starIdx = std::string_view::npos;
        size_t matchIdx = 0;
        while (ti < text.size()) {
            if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == text[ti])) {
                ++ti;
                ++pi;
            } else if (pi < pattern.size() && pattern[pi] == '*') {
                starIdx = pi++;
                matchIdx = ti;
            } else if (starIdx != std::string_view::npos) {
                pi = starIdx + 1;
                ti = ++matchIdx;
            } else {
                return false;
            }
        }
        while (pi < pattern.size() && pattern[pi] == '*')
            ++pi;
        return pi == pattern.size();
    }

    int matchIntentPattern(std::string_view name, std::string_view pattern)
    {
        if (name.empty() || pattern.empty())
            return 0;
        const std::string lowName = toLowerAscii(name);
        const std::string lowPat = toLowerAscii(pattern);
        if (lowPat.find('*') != std::string::npos || lowPat.find('?') != std::string::npos)
            return globMatch(lowName, lowPat) ? 1 : 0;
        if (lowName == lowPat)
            return 2;
        size_t pos = lowName.find(lowPat);
        while (pos != std::string::npos) {
            const size_t end = pos + lowPat.size();
            bool leftOk = (pos == 0);
            if (!leftOk) {
                const unsigned char prev = static_cast<unsigned char>(name[pos - 1]);
                const unsigned char cur = static_cast<unsigned char>(name[pos]);
                leftOk = !std::isalnum(prev) || (std::islower(prev) && std::isupper(cur));
            }
            bool rightOk = (end == name.size());
            if (!rightOk) {
                const unsigned char prev = static_cast<unsigned char>(name[end - 1]);
                const unsigned char next = static_cast<unsigned char>(name[end]);
                rightOk = !std::isalnum(next) || (std::islower(prev) && std::isupper(next));
            }
            if (leftOk && rightOk)
                return 1;
            pos = lowName.find(lowPat, pos + 1);
        }
        return 0;
    }

    bool resolveIntentForNames(const std::vector<IntentRule>& rules,
        IntentRule::Scope targetScope,
        const std::string& primaryName,
        const std::string& secondaryName,
        AutoRemesher::UsageIntent* outIntent)
    {
        int bestScore = -1;
        bool matched = false;
        AutoRemesher::UsageIntent bestIntent = AutoRemesher::UsageIntent::Default;
        for (const IntentRule& rule : rules) {
            if (rule.scope != IntentRule::Scope::Any && rule.scope != targetScope)
                continue;
            const int rank = std::max(matchIntentPattern(primaryName, rule.pattern),
                matchIntentPattern(secondaryName, rule.pattern));
            if (rank <= 0)
                continue;
            const int score = (rank == 2 ? 4 : 0) + (rule.scope == targetScope ? 2 : 0);
            if (!matched || score >= bestScore) {
                bestScore = score;
                bestIntent = rule.intent;
                matched = true;
            }
        }
        if (matched)
            *outIntent = bestIntent;
        return matched;
    }

} // namespace

bool parseIntentMapSpec(std::string_view spec,
    std::vector<IntentRule>* outRules,
    std::string* error)
{
    if (nullptr == outRules)
        return false;
    outRules->clear();
    if (trimAscii(spec).empty()) {
        if (nullptr != error)
            *error = "empty intent map";
        return false;
    }
    size_t start = 0;
    while (start <= spec.size()) {
        const size_t comma = spec.find(',', start);
        const std::string_view item = trimAscii(
            comma == std::string_view::npos ? spec.substr(start) : spec.substr(start, comma - start));
        if (item.empty()) {
            if (nullptr != error)
                *error = "empty rule in '" + std::string(spec) + "'";
            return false;
        }
        const size_t eq = item.find('=');
        if (eq == std::string_view::npos) {
            if (nullptr != error)
                *error = "expected KEY=INTENT in '" + std::string(item) + "'";
            return false;
        }
        std::string_view key = trimAscii(item.substr(0, eq));
        const std::string val = toLowerAscii(trimAscii(item.substr(eq + 1)));
        IntentRule rule;
        if (startsWithIgnoreCase(key, "mat:")) {
            rule.scope = IntentRule::Scope::Material;
            key = trimAscii(key.substr(4));
        } else if (startsWithIgnoreCase(key, "node:")) {
            rule.scope = IntentRule::Scope::Node;
            key = trimAscii(key.substr(5));
        }
        if (key.empty()) {
            if (nullptr != error)
                *error = "empty pattern in '" + std::string(item) + "'";
            return false;
        }
        if (!parseIntentValue(val, &rule.intent)) {
            if (nullptr != error)
                *error = "unknown intent '" + val + "' (default|static-detail|rigged-deform|cloth-sim)";
            return false;
        }
        rule.pattern = std::string(key);
        outRules->push_back(std::move(rule));
        if (comma == std::string_view::npos)
            break;
        start = comma + 1;
    }
    return !outRules->empty();
}

void gltfTargetNames(const GltfScene& scene,
    size_t targetIndex,
    std::string* nodeName,
    std::string* meshName)
{
    if (nullptr != nodeName)
        nodeName->clear();
    if (nullptr != meshName)
        meshName->clear();
    if (targetIndex >= scene.targets.size())
        return;
    const GltfMeshTarget& target = scene.targets[targetIndex];
    if (nullptr != nodeName && target.node >= 0) {
        const JsonValue* nodes = scene.json.find("nodes");
        if (nullptr != nodes && nodes->isArray() && static_cast<size_t>(target.node) < nodes->size()) {
            const JsonValue* name = nodes->at(static_cast<size_t>(target.node)).find("name");
            if (nullptr != name && name->isString())
                *nodeName = name->text;
        }
    }
    if (nullptr != meshName) {
        const JsonValue* meshes = scene.json.find("meshes");
        if (nullptr != meshes && meshes->isArray() && target.mesh < meshes->size()) {
            const JsonValue* name = meshes->at(target.mesh).find("name");
            if (nullptr != name && name->isString())
                *meshName = name->text;
        }
    }
}

AutoRemesher::UsageIntent usageIntentOf(const Options& options)
{
    if (options.intent == "static-detail")
        return AutoRemesher::UsageIntent::StaticDetail;
    if (options.intent == "rigged-deform")
        return AutoRemesher::UsageIntent::RiggedDeform;
    if (options.intent == "cloth-sim")
        return AutoRemesher::UsageIntent::ClothSim;
    return AutoRemesher::UsageIntent::Default;
}

void configureRemesher(AutoRemesher::AutoRemesher* target,
    const Options& options,
    const RemeshRunConfig& config)
{
    if (nullptr == target)
        return;

    const double edgeScaling = nullptr != config.params ? config.params->edgeScaling : options.edgeScaling.value_or(1.0);
    const double adaptivity = nullptr != config.params ? config.params->adaptivity : options.adaptivity.value_or(0.5);
    const double anisotropy = nullptr != config.params ? config.params->anisotropy : options.anisotropy.value_or(0.0);
    const double sharpEdgeDegrees = nullptr != config.params
        ? config.params->sharpEdgeDegrees
        : options.sharpEdgeDegrees.value_or(60.0);
    const double smoothNormalDegrees = nullptr != config.params
        ? config.params->smoothNormalDegrees
        : options.smoothNormalDegrees.value_or(0.0);
    const AutoRemesher::FeaturePolicy featurePolicy = nullptr != config.params
        ? config.params->featurePolicy
        : options.featurePolicy;

    target->setTargetTriangleCount(config.targetQuads * 2);
    target->setScaling(edgeScaling);
    target->setGradientAdaptivity(adaptivity);
    target->setAnisotropy(anisotropy);
    target->setSharpEdgeDegrees(sharpEdgeDegrees);
    target->setFeaturePolicy(featurePolicy);
    target->setSmoothNormalDegrees(smoothNormalDegrees);
    if (nullptr != config.vertexDensityWeights && !config.vertexDensityWeights->empty())
        target->setVertexDensityWeights(*config.vertexDensityWeights);
    if (config.materialBoundariesActive && nullptr != config.faceMaterialIds && !config.faceMaterialIds->empty())
        target->setFaceMaterialIds(*config.faceMaterialIds);
    if (nullptr != config.faceGroupIds && !config.faceGroupIds->empty())
        target->setFaceGroupIds(*config.faceGroupIds);
    if (nullptr != config.faceMaterialIds && !config.faceMaterialIds->empty()
        && (0 == config.triangleCount || config.faceMaterialIds->size() == config.triangleCount))
        target->setSkinningFaceMaterials(*config.faceMaterialIds);
    target->setTransferSkinning(config.transferSkinning);
    target->setMaximumBoneInfluences(options.maxBoneInfluences);
    AutoRemesher::UsageIntent baseIntent = usageIntentOf(options);
    if (!options.intentMap.empty()) {
        resolveIntentForNames(options.intentMap, IntentRule::Scope::Node,
            config.nodeName, config.meshName, &baseIntent);
        if (nullptr != config.faceMaterialIds && !config.faceMaterialIds->empty()
            && nullptr != config.materialNames && !config.materialNames->empty()) {
            std::vector<AutoRemesher::UsageIntent> matIntents(config.materialNames->size(), baseIntent);
            for (size_t m = 0; m < config.materialNames->size(); ++m) {
                resolveIntentForNames(options.intentMap, IntentRule::Scope::Material,
                    (*config.materialNames)[m], std::string(), &matIntents[m]);
            }
            std::vector<AutoRemesher::UsageIntent> faceIntents(config.faceMaterialIds->size(), baseIntent);
            bool allSame = true;
            for (size_t f = 0; f < config.faceMaterialIds->size(); ++f) {
                const int m = (*config.faceMaterialIds)[f];
                if (m >= 0 && static_cast<size_t>(m) < matIntents.size())
                    faceIntents[f] = matIntents[static_cast<size_t>(m)];
                if (faceIntents[f] != faceIntents[0])
                    allSame = false;
            }
            if (allSame && !faceIntents.empty())
                baseIntent = faceIntents[0];
            else if (!allSame)
                target->setFaceIntents(faceIntents);
        } else if (nullptr != config.faceGroupIds && !config.faceGroupIds->empty()
            && nullptr != config.groupNames && !config.groupNames->empty()) {
            std::vector<AutoRemesher::UsageIntent> groupIntents(config.groupNames->size(), baseIntent);
            for (size_t g = 0; g < config.groupNames->size(); ++g) {
                resolveIntentForNames(options.intentMap, IntentRule::Scope::Material,
                    (*config.groupNames)[g], std::string(), &groupIntents[g]);
            }
            std::vector<AutoRemesher::UsageIntent> faceIntents(config.faceGroupIds->size(), baseIntent);
            bool allSame = true;
            for (size_t f = 0; f < config.faceGroupIds->size(); ++f) {
                const int g = (*config.faceGroupIds)[f];
                if (g >= 0 && static_cast<size_t>(g) < groupIntents.size())
                    faceIntents[f] = groupIntents[static_cast<size_t>(g)];
                if (faceIntents[f] != faceIntents[0])
                    allSame = false;
            }
            if (allSame && !faceIntents.empty())
                baseIntent = faceIntents[0];
            else if (!allSame)
                target->setFaceIntents(faceIntents);
        }
    }
    target->setUsageIntent(baseIntent);
    if (nullptr != config.skinning && config.skinning->valid(config.vertexCount))
        target->setSkinningData(*config.skinning);
    target->setExactTargetQuads(options.exactTargetQuads);
    target->setRelativePositionTolerance(options.relativeTolerance);
    target->setIslandAreaFraction(options.keepIslandFraction);
    target->setWeldPatches(options.weldPatches);
    // Only when the command line named them: the pipeline owns the default, so
    // an absent flag must not restate it (and a table edit cannot move it).
    if (options.gradedHoles)
        target->setGradedHoleFilling(*options.gradedHoles);
    target->setProjectedHoleCaps(options.projectedCaps);
    if (options.sealClosedInputHoles)
        target->setSealClosedInputHoles(*options.sealClosedInputHoles);
    if (options.keepOpenBoundaries)
        target->setKeepOpenBoundaries(true);
    target->setCleanDegenerate(options.cleanDegenerate);
    target->setRemoveDebrisRatio(options.removeDebrisRatio);
    target->setMinIslandFaces(options.minIslandFaces);
    target->setAutoFixWinding(options.autoFixWinding);
    target->setFillSmallHoles(options.fillSmallHoles);
    target->setStitchCracksTolerance(options.stitchCracksTolerance);
    target->setRepairNonManifoldEdges(options.repairNonManifold);
    target->setSimplifyGenus(options.simplifyGenus);
    target->setGenusVoxelScale(options.genusVoxelScale);
    target->setGenusSealRadius(options.genusSealRadius);
    target->setLocalRemesh(options.localRemesh);
    target->setMaximumAspect(options.maxAspect);
    target->setCoverAttempts(options.coverAttempts);
    target->setCurlMode(options.curlMode);
    // Only when the caller stated it: the default 1.0 already is the library
    // default, and passing it unconditionally would relabel every run's
    // calibration as "caller".
    if (options.assumeYield)
        target->setBudgetCalibration(AutoRemesher::BudgetCalibration(*options.assumeYield));
    target->setExportUvs(config.forSearch ? false : options.writeUvs);
    target->setUvPacking(!config.forSearch && options.uvPacking && options.uvMode != "vertex");
    target->setUvPackItemFaces(options.uvPackItemFaces);
    if (options.uvMargin) {
        const double margin = *options.uvMargin > 0.0 ? -20.0 * (*options.uvMargin) : *options.uvMargin;
        target->setUvPackMargin(margin);
    }
    target->setUvPackByMaterial(options.uvPackByMaterial);
    target->setUvRelaxIterations(options.uvRelax);
    target->setUvPaddingPixels(options.uvPaddingPx);
    target->setBakeResolution(options.bakeResolution);
    target->setUvPackRepairAttempts(options.uvPackRepairs);
    target->setUvSplitSelfOverlap(options.uvSplitSelfOverlap);
    target->setUvOverlapTarget(options.uvOverlapTarget);
    target->setMeasureDeviation(!config.forSearch && config.measureDeviation);
    target->setTwistRelaxIterations(config.forSearch ? 0 : options.twistRelax);
    target->setTwistRelaxStrength(options.twistRelaxStrength);
    // #106: the limit fit is an output-shape correction, so it is off during the
    // candidate search: the search compares topology, and every candidate would pay
    // a BVH projection per unpinned vertex to be compared on a number it does not
    // read.  The winner is finalized with the flag as given.
    target->setSubdLimitFit(!config.forSearch && options.subdLimitFit);
    target->setMeasureFlow(config.forSearch ? true : options.measureFlow);
    target->setFeatureDegrees(options.featureDegrees);
    target->setUpsampleSmooth(options.upsampleSmooth);
    target->setUpsampleLevels(options.upsampleLevels);
    target->setUpsampleMode(options.upsampleMode == "phong"
            ? AutoRemesher::UpsampleMode::Phong
            : AutoRemesher::UpsampleMode::Loop);
    if (options.upsampleSmooth && options.upsampleMode == "phong") {
        if (nullptr != config.inputFaceCornerNormals && !config.inputFaceCornerNormals->empty())
            target->setInputFaceCornerNormals(*config.inputFaceCornerNormals);
        else if (nullptr != config.inputVertexNormals && !config.inputVertexNormals->empty())
            target->setInputVertexNormals(*config.inputVertexNormals);
    }
    target->setSymmetryAxis(config.forSearch ? 0 : options.symmetryAxis);
    if (!config.forSearch && options.symmetryPlane)
        target->setSymmetryPlane(*options.symmetryPlane);
    target->setSymmetryTolerance(options.symmetryTolerance);
    int symmetryModeInt = 0;
    if (options.symmetryMode == "check")
        symmetryModeInt = 1;
    else if (options.symmetryMode == "snap")
        symmetryModeInt = 2;
    else if (options.symmetryMode == "soft-snap")
        symmetryModeInt = 3;
    else if (options.symmetryMode == "pre-mirror")
        symmetryModeInt = 4;
    target->setSymmetryMode(symmetryModeInt);
    target->setSymmetryKeepPositive(options.symmetryKeepPositive);
    if (config.sharedPreprocess)
        target->setSharedPreprocess(config.sharedPreprocess);
    target->setReportEnabled(!config.forSearch && config.reportEnabled);
    if (nullptr != config.progressSink) {
        const bool traceMemory = !config.forSearch && AutoRemesher::environmentPresent(AutoRemesher::EnvironmentVariable::Trace);
        if (!config.forSearch && config.emitProgress)
            target->setProgressHandler(traceMemory ? reportProgressWithTrace : reportProgress);
        else
            target->setProgressHandler(traceMemory ? reportCancelOnlyWithTrace : reportCancelOnly);
        target->setTag(config.progressSink);
    }
}

} // namespace cli
