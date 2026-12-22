#ifndef UTILS_POOL_STATS_HPP
#define UTILS_POOL_STATS_HPP

#include <cstddef>

namespace utils
{
using std::size_t;

// Snapshot of a connection pool, reported by the `inspect` admin command.
// Kept in its own header so IDao (which must not pull in the MySQL client
// headers) can return it.
struct PoolStats
{
    size_t poolSize;
    size_t borrowedSize;
};

} // namespace utils

#endif
