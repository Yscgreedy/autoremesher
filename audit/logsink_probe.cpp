// Evidence for the P1-3 logging change: lines written before a sink exists are
// held and handed over when one is installed, instead of being dropped.
//
//   g++ -std=c++17 -I src audit/logsink_probe.cpp -o build/logsink_probe.exe
//   build/logsink_probe.exe
//
// Expected, in this order:
//   [1] 1 before any sink
//   [1] 2 also before any sink
//   [1] 3 after the sink
// The Debug line written before the sink stays silent: the level is Normal, so it
// is filtered exactly as it would be with a sink installed.
#include <core/base/logging.h>

#include <cstdio>

static void sink(int level, const char* message)
{
    std::printf("[%d] %s", level, message);
}

int main()
{
    AutoRemesher::Log::write(AutoRemesher::Log::Normal, "1 before any sink\n");
    AutoRemesher::Log::write(AutoRemesher::Log::Normal, "2 also before any sink\n");
    AutoRemesher::Log::write(AutoRemesher::Log::Debug, "debug before the sink: must stay silent\n");
    AutoRemesher::Log::setSink(&sink);
    AutoRemesher::Log::write(AutoRemesher::Log::Normal, "3 after the sink\n");

    // The queue is drained, so installing a second sink replays nothing.
    std::printf("--- second sink ---\n");
    AutoRemesher::Log::setSink(&sink);
    return 0;
}
