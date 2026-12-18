#pragma once
#include <cstddef>

namespace HalMemory {
struct Heap {
  size_t freeBytes;
  size_t largestBlockBytes = 0;
  size_t totalBytes = 0;
};
inline Heap getInternalHeap() { return {1024 * 1024}; }
inline Heap getDefaultHeap() { return {1024 * 1024, 1024 * 1024, 1024 * 1024}; }
inline Heap getPsramHeap() { return {0, 0, 0}; }
}  // namespace HalMemory
