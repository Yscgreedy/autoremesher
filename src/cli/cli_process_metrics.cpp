#include "cli_process_metrics.h"

#include "cli_report.h"

#include <core/base/processmemory.h>

#include <cstdio>
#include <mutex>

namespace cli {

namespace {

    void emitMemoryTrace(ProgressSink* sink, float progress, const char* status)
    {
        if (nullptr == sink || g_interrupted.load() || nullptr == status || '\0' == status[0])
            return;
        std::scoped_lock lock(sink->mutex);
        const AutoRemesher::ProcessMemorySnapshot memory = AutoRemesher::readProcessMemory();
        if (memory.workingSetBytes > 0 || memory.peakWorkingSetBytes > 0) {
            fprintf(stderr, "[trace %.3f | ws %.1f MB / peak %.1f MB] %s\n", progress,
                memory.workingSetBytes / (1024.0 * 1024.0),
                memory.peakWorkingSetBytes / (1024.0 * 1024.0),
                status);
        } else {
            fprintf(stderr, "[trace %.3f] %s\n", progress, status);
        }
        fflush(stderr);
    }

} // namespace

size_t peakWorkingSetBytes()
{
    return AutoRemesher::readProcessMemory().peakWorkingSetBytes;
}

void reportProgressWithTrace(void* tag, float progress, const char* status)
{
    emitMemoryTrace(static_cast<ProgressSink*>(tag), progress, status);
    reportProgress(tag, progress, status);
}

void reportCancelOnlyWithTrace(void* tag, float progress, const char* status)
{
    emitMemoryTrace(static_cast<ProgressSink*>(tag), progress, status);
    reportCancelOnly(tag, progress, status);
}

}
