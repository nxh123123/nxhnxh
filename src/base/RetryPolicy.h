#pragma once
#include <algorithm>
#include <cstdint>

namespace sv {
inline bool canRetry(bool transient, std::uint64_t attempt, unsigned maximum) {
    return transient && attempt < maximum;
}
inline unsigned retryDelay(std::uint64_t attempt, unsigned base) {
    unsigned delay = std::min(300u,base);
    for (std::uint64_t i = 1; i < attempt && delay < 300; ++i) delay = std::min(300u,delay*2);
    return delay;
}
}
