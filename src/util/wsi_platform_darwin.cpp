#include "wsi_platform.hpp"
#include <cstdlib>

namespace dxmt::wsi {

void *aligned_malloc(size_t size, size_t alignment) {
  // aligned_alloc takes (alignment, size) and requires size to be a multiple of alignment.
  size_t rounded = (size + alignment - 1) / alignment * alignment;
  return aligned_alloc(alignment, rounded ? rounded : alignment);
}

void aligned_free(void *ptr) { return free(ptr); }

} // namespace dxmt::wsi