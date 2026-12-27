#pragma once
#include <windows.h>

namespace action75 {
// Selection and plug-in creation allocate short-lived decoded images, shader
// data and validation structures. Ask Windows to decommit unused heap pages
// once on the loading thread. Never evict live pages or poll while rendering.
inline void releaseLoadScratch() noexcept {
#ifdef HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION
  HEAP_OPTIMIZE_RESOURCES_INFORMATION options{HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
  (void)HeapSetInformation(nullptr, HeapOptimizeResources, &options, sizeof(options));
#endif
}
} // namespace action75
