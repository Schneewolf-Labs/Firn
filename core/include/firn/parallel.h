#pragma once
// Row-band parallelism for the pixel loops that dominate on large images.
// `fn(y0, y1)` handles rows [y0, y1); small or nested jobs run inline on the
// caller. Backed by a persistent worker pool in core/src/parallel.cpp so
// repeated calls (multi-layer composites, multi-pass filters) pay no thread
// creation cost.
#include <cstddef>
#include <type_traits>

namespace firn::parallel {

int worker_count();

namespace detail {
void run_bands(int height, size_t work_per_row, void (*fn)(void*, int, int), void* ctx);
}  // namespace detail

template <class F>
void rows(int height, size_t work_per_row, F&& fn) {
    if (height <= 0) return;
    if (height == 1) {
        fn(0, 1);
        return;
    }
    using Fn = std::remove_reference_t<F>;
    detail::run_bands(
        height, work_per_row,
        [](void* ctx, int y0, int y1) { (*static_cast<Fn*>(ctx))(y0, y1); },
        static_cast<void*>(&fn));
}

}  // namespace firn::parallel
