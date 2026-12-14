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
#ifndef AUTOREMESHER_BASE_ENVIRONMENT_H
#define AUTOREMESHER_BASE_ENVIRONMENT_H

// Every environment variable the core consults is read through one funnel that
// records the name/value on first use, so a result report can state the
// environment it ran under instead of leaving the reader to diff two shells.
// The recorded value is the one the static locals were initialised from;
// changing an env var mid-process still does not re-initialise them, so the
// report describes the run, not the shell it is read from.
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace AutoRemesher {

struct EnvironmentRead {
    std::string name;
    std::string value;
    bool present = false;
};

inline std::map<std::string, EnvironmentRead>& environmentRecords()
{
    static std::map<std::string, EnvironmentRead> records;
    return records;
}

inline std::mutex& environmentMutex()
{
    static std::mutex mutex;
    return mutex;
}

// Returns the same pointer std::getenv would, but only after recording the read.
// A map (not a vector) keeps every stored string's address stable across later
// inserts, so the returned pointer stays valid for the process lifetime.
[[nodiscard]] inline const char* getEnvironment(const char* name)
{
    std::scoped_lock lock(environmentMutex());
    std::map<std::string, EnvironmentRead>& records = environmentRecords();
    if (const auto found = records.find(name); found != records.end())
        return found->second.present ? found->second.value.c_str() : nullptr;
    const char* value = std::getenv(name);
    EnvironmentRead read;
    read.name = name;
    read.value = value ? value : "";
    read.present = nullptr != value;
    const auto [insertedIt, inserted] = records.emplace(name, read);
    (void)inserted;
    return insertedIt->second.present ? insertedIt->second.value.c_str() : nullptr;
}

// Sorted by name (std::map), one entry per variable the core has consulted so far.
[[nodiscard]] inline std::vector<EnvironmentRead> environmentReads()
{
    std::scoped_lock lock(environmentMutex());
    std::vector<EnvironmentRead> reads;
    for (const auto& [name, entry] : environmentRecords()) {
        (void)name;
        reads.push_back(entry);
    }
    return reads;
}

} // namespace AutoRemesher

#endif
