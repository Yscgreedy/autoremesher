/*
 * AutoRemesher headless CLI - single AutoRemesher configuration entry (#59).
 *
 * Single-mesh (main.cpp), multi-mesh (cli_multi_mesh.cpp) and LOD levels
 * (cli_gltf_lod.cpp) used to maintain three copies of the Options -> setters
 * mapping, so a newly added core knob could be dropped on the secondary paths.
 * All three now go through configureRemesher(), supplying only the per-run
 * overrides in RemeshRunConfig.
 */
#include "cli_internal.h"

namespace cli {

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

    const double edgeScaling = nullptr != config.params ? config.params->edgeScaling : options.edgeScaling;
    const double adaptivity = nullptr != config.params ? config.params->adaptivity : options.adaptivity;
    const double anisotropy = nullptr != config.params ? config.params->anisotropy : options.anisotropy;
    const double sharpEdgeDegrees = nullptr != config.params
        ? config.params->sharpEdgeDegrees
        : options.sharpEdgeDegrees;
    const double smoothNormalDegrees = nullptr != config.params
        ? config.params->smoothNormalDegrees
        : options.smoothNormalDegrees;

    target->setTargetTriangleCount(config.targetQuads * 2);
    target->setScaling(edgeScaling);
    target->setGradientAdaptivity(adaptivity);
    target->setAnisotropy(anisotropy);
    target->setSharpEdgeDegrees(sharpEdgeDegrees);
    target->setSmoothNormalDegrees(smoothNormalDegrees);
    if (nullptr != config.vertexDensityWeights && !config.vertexDensityWeights->empty())
        target->setVertexDensityWeights(*config.vertexDensityWeights);
    if (config.materialBoundariesActive && nullptr != config.faceMaterialIds && !config.faceMaterialIds->empty())
        target->setFaceMaterialIds(*config.faceMaterialIds);
    if (nullptr != config.faceMaterialIds && !config.faceMaterialIds->empty()
        && (0 == config.triangleCount || config.faceMaterialIds->size() == config.triangleCount))
        target->setSkinningFaceMaterials(*config.faceMaterialIds);
    target->setTransferSkinning(config.transferSkinning);
    target->setUsageIntent(usageIntentOf(options));
    if (nullptr != config.skinning && config.skinning->valid(config.vertexCount))
        target->setSkinningData(*config.skinning);
    target->setExactTargetQuads(options.exactTargetQuads);
    target->setRelativePositionTolerance(options.relativeTolerance);
    target->setIslandAreaFraction(options.keepIslandFraction);
    target->setWeldPatches(options.weldPatches);
    // Only when the command line named them: the pipeline owns the default, so
    // an absent flag must not restate it (and a table edit cannot move it).
    if (options.gradedHolesSet)
        target->setGradedHoleFilling(options.gradedHoles);
    target->setProjectedHoleCaps(options.projectedCaps);
    if (options.sealClosedInputHolesSet)
        target->setSealClosedInputHoles(options.sealClosedInputHoles);
    target->setCleanDegenerate(options.cleanDegenerate);
    target->setLocalRemesh(options.localRemesh);
    target->setMaximumAspect(options.maxAspect);
    target->setCoverAttempts(options.coverAttempts);
    target->setCurlMode(options.curlMode);
    // Only when the caller stated it: the default 1.0 already is the library
    // default, and passing it unconditionally would relabel every run's
    // calibration as "caller".
    if (options.assumeYieldSet)
        target->setBudgetCalibration(AutoRemesher::BudgetCalibration(options.assumeYield));
    target->setExportUvs(config.forSearch ? false : options.writeUvs);
    target->setUvPacking(!config.forSearch && options.uvPacking && options.uvMode != "vertex");
    target->setUvPackItemFaces(options.uvPackItemFaces);
    if (options.uvMarginSet) {
        const double margin = options.uvMargin > 0.0 ? -20.0 * options.uvMargin : options.uvMargin;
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
    target->setMeasureFlow(config.forSearch ? true : options.measureFlow);
    target->setFeatureDegrees(options.featureDegrees);
    target->setUpsampleSmooth(options.upsampleSmooth);
    target->setUpsampleLevels(options.upsampleLevels);
    target->setSymmetryAxis(config.forSearch ? 0 : options.symmetryAxis);
    if (!config.forSearch && options.symmetryPlaneSet)
        target->setSymmetryPlane(options.symmetryPlane);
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
    target->setReportEnabled(!config.forSearch && config.reportEnabled);
    if (nullptr != config.progressSink) {
        if (!config.forSearch && config.emitProgress)
            target->setProgressHandler(reportProgress);
        else
            target->setProgressHandler(reportCancelOnly);
        target->setTag(config.progressSink);
    }
}

} // namespace cli
