#pragma once

#include <algorithm>
#include <cstddef>
#include <unordered_set>
#include <vector>
#ifdef RZNODE_USE_TBB
#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>
#endif

namespace rznode::schedule {

// Preserve the supplied topological order. An unsafe task occupies its own
// batch. A dependency on this batch starts another one, even for pure tasks.
template<class Key>
class BatchBuilder {
    std::unordered_set<Key> batch;
    size_t start = 0;

   public:
    bool contains(Key key) const
    {
        return batch.contains(key);
    }

    size_t append(size_t i, Key key, bool safe, bool depends_on_batch)
    {
        if (!safe || depends_on_batch) {
            batch.clear();
            start = i;
        }
        size_t first = start;
        if (safe)
            batch.insert(key);
        else
            start = i + 1;
        return first;
    }
};

// Workers have private result slots. Only the caller publishes results,
// reduces gradients, or calls observers. A limit of 0 uses the default arena.
template<class Result, class End, class Needed, class Run, class Commit>
size_t execute(
    size_t count,
    unsigned limit,
    End end_of,
    Needed needed,
    Run run,
    Commit commit)
{
    size_t parallel_batches = 0;
    for (size_t first = 0; first < count;) {
        const size_t end = end_of(first);
#ifdef RZNODE_USE_TBB
        size_t misses = 0;
        if (limit != 1 && end > first + 1) {
            for (size_t i = first; i < end && misses < 2; ++i)
                misses += needed(i) ? 1 : 0;
        }
        if (misses > 1) {
            std::vector<Result> results(end - first);
            auto dispatch = [&] {
                tbb::parallel_for(
                    first, end, [&](size_t i) { run(i, results[i - first]); });
            };
            if (limit) {
                tbb::task_arena arena(
                    static_cast<int>(std::min<size_t>(limit, end - first)));
                arena.execute(dispatch);
            }
            else {
                dispatch();
            }
            ++parallel_batches;
            for (size_t i = first; i < end; ++i)
                commit(i, results[i - first]);
            first = end;
            continue;
        }
#endif
        while (first < end) {
            Result result{};
            run(first, result);
            commit(first, result);
            ++first;
        }
    }
    return parallel_batches;
}
}  // namespace rznode::schedule
