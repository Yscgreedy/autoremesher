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
 *  The above copyright notice and this permission notice shall be included in
 *  all copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#include <core/base/processmemory.h>

#include <algorithm>
#include <cstdio>

#if defined(_WIN32)
// Two blocks on purpose: clang-format sorts a block alphabetically, and
// <psapi.h> needs the base types <windows.h> defines.
#include <windows.h>

#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/resource.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace AutoRemesher {

ProcessMemorySnapshot readProcessMemory()
{
    ProcessMemorySnapshot snapshot;
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters {};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, counters.cb)) {
        snapshot.workingSetBytes = static_cast<size_t>(counters.WorkingSetSize);
        snapshot.peakWorkingSetBytes = static_cast<size_t>(counters.PeakWorkingSetSize);
    }
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info {};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (KERN_SUCCESS == task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count))
        snapshot.workingSetBytes = static_cast<size_t>(info.resident_size);
    struct rusage usage { };
    if (0 == getrusage(RUSAGE_SELF, &usage)) {
        // ru_maxrss is in bytes on macOS.
        snapshot.peakWorkingSetBytes = static_cast<size_t>(usage.ru_maxrss);
    }
    snapshot.peakWorkingSetBytes = std::max(snapshot.peakWorkingSetBytes, snapshot.workingSetBytes);
#elif defined(__linux__)
    if (FILE* statm = std::fopen("/proc/self/statm", "r")) {
        unsigned long long totalPages = 0;
        unsigned long long residentPages = 0;
        if (2 == std::fscanf(statm, "%llu %llu", &totalPages, &residentPages)) {
            const long pageSize = sysconf(_SC_PAGESIZE);
            if (pageSize > 0)
                snapshot.workingSetBytes = static_cast<size_t>(residentPages) * static_cast<size_t>(pageSize);
        }
        std::fclose(statm);
    }
    struct rusage usage { };
    if (0 == getrusage(RUSAGE_SELF, &usage)) {
        // ru_maxrss is in kibibytes on Linux.
        snapshot.peakWorkingSetBytes = static_cast<size_t>(usage.ru_maxrss) * 1024u;
    }
    snapshot.peakWorkingSetBytes = std::max(snapshot.peakWorkingSetBytes, snapshot.workingSetBytes);
#endif
    return snapshot;
}

} // namespace AutoRemesher
