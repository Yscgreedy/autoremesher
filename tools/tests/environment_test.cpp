/*
 * Regression for the environment variable registry: names/defaults stay unique
 * and sorted, and every read through the registry is recorded for runConfig.env.
 */
#include <core/base/environment.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

using AutoRemesher::environmentPresent;
using AutoRemesher::environmentReads;
using AutoRemesher::EnvironmentVariable;
using AutoRemesher::environmentVariableInfo;
using AutoRemesher::getEnvironment;

namespace {
int failures = 0;

void check(bool condition, const char* what)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

bool setVariable(const char* name, const char* value)
{
#if defined(_WIN32)
    return 0 == _putenv_s(name, value);
#else
    return 0 == setenv(name, value, 1);
#endif
}

bool unsetVariable(const char* name)
{
#if defined(_WIN32)
    return 0 == _putenv_s(name, "");
#else
    return 0 == unsetenv(name);
#endif
}

void testRegistryMetadata()
{
    check(sizeof(AutoRemesher::kEnvironmentVariables) / sizeof(AutoRemesher::kEnvironmentVariables[0])
            == static_cast<size_t>(EnvironmentVariable::Count),
        "registry has one row per variable");
    std::set<std::string> names;
    std::string previous;
    for (size_t index = 0; index < static_cast<size_t>(EnvironmentVariable::Count); ++index) {
        const EnvironmentVariable variable = static_cast<EnvironmentVariable>(index);
        const AutoRemesher::EnvironmentVariableInfo& info = environmentVariableInfo(variable);
        check(info.variable == variable, "row is indexed by its own enum value");
        check(nullptr != info.name && '\0' != info.name[0], "variable has a name");
        check(nullptr != info.defaultValue && '\0' != info.defaultValue[0], "variable has a default");
        check(nullptr != info.description && '\0' != info.description[0], "variable has a description");
        check(names.insert(info.name).second, "variable names are unique");
        if (index > 0)
            check(previous < info.name, "registry is sorted by name");
        previous = info.name;
    }
    check(environmentVariableInfo(EnvironmentVariable::VerifyCharges).testOnly, "AR_VERIFY_CHARGES is test-only");
    check(environmentVariableInfo(EnvironmentVariable::BakeTexelBudget).testOnly, "AR_BAKE_TEXEL_BUDGET is test-only");
    check(environmentVariableInfo(EnvironmentVariable::NoVertexCache).testOnly, "AUTO_REMESH_NO_VERTEX_CACHE is test-only");
    check(environmentVariableInfo(EnvironmentVariable::NoVertexFetch).testOnly, "AUTO_REMESH_NO_VERTEX_FETCH is test-only");
    check(!environmentVariableInfo(EnvironmentVariable::LegacyExtract).testOnly, "AR_LEGACY_EXTRACT is a compatibility switch");
}

void testRegistryReadsAreRecorded()
{
    check(setVariable("AR_BAKE_TEXEL_BUDGET", "1000"), "set AR_BAKE_TEXEL_BUDGET");
    const char* budget = getEnvironment(EnvironmentVariable::BakeTexelBudget);
    check(nullptr != budget && 0 == std::strcmp(budget, "1000"), "registered value is returned");

    bool budgetRecorded = false;
    for (const AutoRemesher::EnvironmentRead& read : environmentReads()) {
        if ("AR_BAKE_TEXEL_BUDGET" == read.name) {
            budgetRecorded = read.present && "1000" == read.value;
            break;
        }
    }
    check(budgetRecorded, "registered read enters environmentReads with its value");

    check(unsetVariable("AR_VERIFY_CHARGES"), "unset AR_VERIFY_CHARGES");
    check(!environmentPresent(EnvironmentVariable::VerifyCharges), "absent switch reports false");
    bool verifyRecorded = false;
    for (const AutoRemesher::EnvironmentRead& read : environmentReads()) {
        if ("AR_VERIFY_CHARGES" == read.name) {
            verifyRecorded = !read.present && read.value.empty();
            break;
        }
    }
    check(verifyRecorded, "absent registered read is recorded as null");
    check(nullptr == getEnvironment("AR_VERIFY_CHARGES"), "legacy string overload keeps its contract");
}

} // namespace

int main()
{
    testRegistryMetadata();
    testRegistryReadsAreRecorded();
    if (0 != failures) {
        std::fprintf(stderr, "%d environment registry check(s) failed\n", failures);
        return 1;
    }
    std::printf("environment registry checks passed\n");
    return 0;
}
