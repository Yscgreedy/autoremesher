/*
 * AutoRemesher headless CLI - process-level metrics quoted in the JSON report.
 */
#ifndef AUTO_REMESHER_CLI_PROCESS_METRICS_H
#define AUTO_REMESHER_CLI_PROCESS_METRICS_H

#include <cstddef>

namespace cli {

// The high-water mark of this process's resident set, in bytes.  It is the one
// number that says how big a machine a job needs, and it cannot be read off the
// mesh: the peak lives in solver factors and remeshing state that are freed long
// before the result is written, so it has to be asked of the OS.  0 on a platform
// that reports neither.
size_t peakWorkingSetBytes();

// Progress callback wrappers installed when AR_TRACE is set so CLI runs emit
// the same [trace ... | ws ... MB / peak ... MB] lines as arbench for
// tools/peak_attr.py without adding overhead to normal runs.
void reportProgressWithTrace(void* tag, float progress, const char* status);
void reportCancelOnlyWithTrace(void* tag, float progress, const char* status);

}

#endif
