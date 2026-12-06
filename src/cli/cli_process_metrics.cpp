#include "cli_process_metrics.h"

#if defined(_WIN32)
// Two blocks on purpose: clang-format sorts a block alphabetically, and
// <psapi.h> needs the base types <windows.h> defines.
#include <windows.h>

#include <psapi.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <sys/resource.h>
#endif

namespace cli {

size_t peakWorkingSetBytes()
{
#if defined(_WIN32)
    // PeakWorkingSetSize is the same counter arbench prints, so a CLI report and
    // a benchmark of the same job can be compared without a conversion.
    // cb is an input: the API rejects a counter block of a size it does not know.
    PROCESS_MEMORY_COUNTERS counters {};
    counters.cb = sizeof(counters);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, counters.cb))
        return 0;
    return static_cast<size_t>(counters.PeakWorkingSetSize);
#elif defined(__APPLE__) || defined(__linux__)
    struct rusage usage;
    if (0 != getrusage(RUSAGE_SELF, &usage))
        return 0;
    // ru_maxrss is bytes on macOS and kilobytes on Linux.
    const size_t reported = static_cast<size_t>(usage.ru_maxrss);
#if defined(__APPLE__)
    return reported;
#else
    return reported * 1024;
#endif
#else
    return 0;
#endif
}

}
