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
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#ifndef AUTO_REMESHER_LOGGING_H
#define AUTO_REMESHER_LOGGING_H
#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace AutoRemesher {

// The core library writes no diagnostics of its own: the application installs a
// sink and picks a level, and everything the library has to say (phase report,
// per-hole notes, debug traces) goes through Log::write().  A library used
// without a sink stays silent instead of spraying a host's stderr, which is what
// the layering gate R4 asks for.
//
// "Silent" used to mean "thrown away", which made the order of two lines in the
// host matter: install the sink first, or the library's first lines are gone.  A
// bounded queue of the last few lines fixes that without breaking the rule -- a
// host that never installs a sink still sees nothing, because nothing is flushed
// until someone asks for it.
namespace Log {

    enum Level {
        Silent = 0,
        Normal = 1,
        Debug = 2,
    };

    // One function per message; level tells the sink how loud the line is.
    typedef void (*Sink)(int level, const char* message);

    // How many lines written before a sink exists are worth keeping.  The window is
    // construction-to-install, so a dozen covers it; the cap is what keeps a
    // headless library from growing a log nobody reads.
    inline constexpr size_t kPendingLimit = 16;

    namespace detail {
        // Both the sink and the level are written once by the host and read from
        // every worker thread that logs, so they are atomics: the plain statics
        // this replaces were a data race the moment a TBB body logged while the
        // host called setSink().  The accessors below load each one once per
        // decision, so a caller cannot see two different values mid-decision.
        inline std::atomic<Sink>& sinkStorage()
        {
            static std::atomic<Sink> value(nullptr);
            return value;
        }

        inline std::atomic<int>& levelStorage()
        {
            static std::atomic<int> value(Normal);
            return value;
        }

        struct Pending {
            std::mutex mutex;
            std::vector<std::pair<int, std::string>> messages;
        };

        inline Pending& pending()
        {
            static Pending value;
            return value;
        }
    } // namespace detail

    // Returned by value rather than by reference: the storage is atomic now, and
    // handing out a reference would push .load()/.store() onto every caller.
    [[nodiscard]] inline Sink sink()
    {
        return detail::sinkStorage().load(std::memory_order_acquire);
    }

    [[nodiscard]] inline int level()
    {
        return detail::levelStorage().load(std::memory_order_relaxed);
    }

    inline void setSink(Sink value)
    {
        // Published before the queue is drained, so a library thread logging during
        // the swap either reaches the new sink directly or has its line picked up
        // by the swap - never both.  A line that still reads the old (null) value
        // and only queues after the swap stays queued; that one-line window is the
        // same one the plain static had.  The sink is never called under the queue
        // lock: it is host code and may log (or block) itself.
        detail::sinkStorage().store(value, std::memory_order_release);
        if (nullptr == value)
            return;
        // Hand over whatever happened before the sink existed, oldest first, so an
        // application that installs it late still sees the start of the run.
        std::vector<std::pair<int, std::string>> queued;
        {
            detail::Pending& queue = detail::pending();
            std::scoped_lock lock(queue.mutex);
            queued.swap(queue.messages);
        }
        for (const auto& [msgLevel, msgText] : queued)
            value(msgLevel, msgText.c_str());
    }

    inline void setLevel(int value)
    {
        // Relaxed: the level only decides whether a line is worth printing, it
        // publishes nothing to the reader.
        detail::levelStorage().store(value, std::memory_order_relaxed);
    }

    [[nodiscard]] inline bool enabled(int neededLevel)
    {
        const Sink current = sink();
        return nullptr != current && level() >= neededLevel;
    }

    inline void write(int neededLevel, const std::string& message)
    {
        // One load of each, and the call goes through that same snapshot: reading
        // sink() again at the call site would let a concurrent setSink(nullptr)
        // turn "enabled" into a null dereference.  write() does not go through
        // enabled() for exactly that reason.
        const Sink current = sink();
        const int currentLevel = level();
        if (nullptr != current && currentLevel >= neededLevel) {
            current(neededLevel, message.c_str());
            return;
        }
        // No sink yet, or a level that filters this line.  Only the first case is
        // worth holding on to.
        if (currentLevel < neededLevel)
            return;
        detail::Pending& queue = detail::pending();
        std::scoped_lock lock(queue.mutex);
        if (queue.messages.size() >= kPendingLimit)
            queue.messages.erase(queue.messages.begin());
        queue.messages.emplace_back(neededLevel, message);
    }

} // namespace Log

}

#endif
