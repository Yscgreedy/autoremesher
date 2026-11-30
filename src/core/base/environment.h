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

// D6: the core consults ten environment variables, four of which change the
// geometry.  They are read through one funnel that records the name/value on
// first use, so a result report can state the environment it ran under instead
// of leaving the reader to diff two shells.  The recorded value is the one the
// static locals were initialised from; changing an env var mid-process still
// does not re-initialise them.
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
inline const char* getEnvironment(const char* name)
{
    std::lock_guard<std::mutex> lock(environmentMutex());
    std::map<std::string, EnvironmentRead>& records = environmentRecords();
    std::map<std::string, EnvironmentRead>::iterator found = records.find(name);
    if (found != records.end())
        return found->second.present ? found->second.value.c_str() : nullptr;
    const char* value = std::getenv(name);
    EnvironmentRead read;
    read.name = name;
    read.value = value ? value : "";
    read.present = nullptr != value;
    std::pair<std::map<std::string, EnvironmentRead>::iterator, bool> inserted = records.emplace(name, read);
    return inserted.first->second.present ? inserted.first->second.value.c_str() : nullptr;
}

// Sorted by name (std::map), one entry per variable the core has consulted so far.
inline std::vector<EnvironmentRead> environmentReads()
{
    std::lock_guard<std::mutex> lock(environmentMutex());
    std::vector<EnvironmentRead> reads;
    for (std::map<std::string, EnvironmentRead>::const_iterator it = environmentRecords().begin();
         it != environmentRecords().end(); ++it)
        reads.push_back(it->second);
    return reads;
}

} // namespace AutoRemesher

#endif
