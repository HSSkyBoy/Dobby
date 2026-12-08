#include "NearMemoryAllocator.h"

#include "dobby_internal.h"

#include "PlatformUtil/ProcessRuntimeUtility.h"

using namespace zz;

#define KB (1024uLL)
#define MB (1024uLL * KB)
#define GB (1024uLL * MB)

#if defined(WIN32)
static const void *memmem(const void *haystack, size_t haystacklen, const void *needle, size_t needlelen) {
  if (!haystack || !needle) {
    return haystack;
  } else {
    const char *h = (const char *)haystack;
    const char *n = (const char *)needle;
    size_t l = needlelen;
    const char *r = h;
    while (l && (l <= haystacklen)) {
      if (*n++ != *h++) {
        r = h;
        n = (const char *)needle;
        l = needlelen;
      } else {
        --l;
      }
      --haystacklen;
    }
    return l ? nullptr : r;
  }
}
#endif

#define min(a, b) (((a) < (b)) ? (a) : (b))
#define max(a, b) (((a) > (b)) ? (a) : (b))

NearMemoryAllocator *NearMemoryAllocator::shared_allocator = nullptr;
NearMemoryAllocator *NearMemoryAllocator::SharedAllocator() {
  if (NearMemoryAllocator::shared_allocator == nullptr) {
    NearMemoryAllocator::shared_allocator = new NearMemoryAllocator();
  }
  return NearMemoryAllocator::shared_allocator;
}

MemBlock *NearMemoryAllocator::allocateNearBlockFromDefaultAllocator(uint32_t size, addr_t pos, size_t search_range,
                                                                     bool executable) {
  addr_t min_valid_addr = (pos > search_range) ? (pos - search_range) : 0;
  addr_t max_valid_addr = ((~addr_t{0} - pos) > search_range) ? (pos + search_range) : ~addr_t{0};

  auto allocateFromDefaultArena = [&](MemoryArena *arena, uint32_t size) -> addr_t {
    addr_t unused_mem_start = arena->cursor_addr;
    addr_t unused_mem_end = arena->addr + arena->size;

    // check if unused region total out of search range
    if (unused_mem_end < min_valid_addr || unused_mem_start > max_valid_addr)
      return 0;

    unused_mem_start = max(unused_mem_start, min_valid_addr);
    unused_mem_end = min(unused_mem_end, max_valid_addr);
    
    // check if invalid
    if(unused_mem_start >= unused_mem_end)
      return 0;
    

    // check if has sufficient memory
    if (unused_mem_end - unused_mem_start < size)
      return 0;
    
    DLOG(0, "[near memory allocator] unused memory from default allocator %p(%p), within pos: %p, serach_range: %p", unused_mem_start, size, pos, search_range);
    return unused_mem_start;
  };

  MemoryArena *arena = nullptr;
  addr_t unused_mem = 0;
  if (executable) {
    for (auto iter = default_allocator->code_arenas.begin(); iter != default_allocator->code_arenas.end(); iter++) {
      arena = *iter;
      unused_mem = allocateFromDefaultArena(arena, size);
      if (!unused_mem)
        continue;

      break;
    }
  } else {
    for (auto iter = default_allocator->data_arenas.begin(); iter != default_allocator->data_arenas.end(); iter++) {
      arena = *iter;
      unused_mem = allocateFromDefaultArena(arena, size);
      if (!unused_mem)
        continue;

      break;
    }
  }
  
  if (!unused_mem)
    return nullptr;
  
  // skip placeholder block
  // FIXME: allocate the placeholder but mark it as freed
  auto placeholder_block_size = unused_mem - arena->cursor_addr;
  arena->allocMemBlock(placeholder_block_size);
  

  auto block = arena->allocMemBlock(size);
  return block;
}

MemBlock *NearMemoryAllocator::allocateNearBlockFromUnusedRegion(uint32_t size, addr_t pos, size_t search_range,
                                                                 bool executable) {
  const size_t page_size = (size_t)OSMemory::PageSize();
  const addr_t page_mask = (addr_t)(page_size - 1);

  const addr_t min_valid_addr = (pos > search_range) ? (pos - search_range) : (addr_t)page_size;
  const addr_t max_valid_addr =
      ((~addr_t{0} - pos) > search_range) ? (pos + search_range) : (~addr_t{0} - (addr_t)page_size);

  const addr_t min_page = (min_valid_addr + page_mask) & ~page_mask;
  const addr_t max_page = (max_valid_addr + 1) & ~page_mask;
  const size_t unused_arena_size = ((size_t)size + page_mask) & ~page_mask;
  if (unused_arena_size == 0 || max_page <= min_page || (max_page - min_page) < unused_arena_size) {
    return nullptr;
  }

  auto regions = ProcessRuntimeUtility::GetProcessMemoryLayout();
  addr_t unused_arena_addr = 0;
  bool has_prev_failure = false;
  addr_t last_failed_dist = 0;
  addr_t last_failed_addr = 0;

  for (int attempt = 0; attempt < 4; ++attempt) {
    addr_t best_addr = 0;
    addr_t best_dist = ~addr_t{0};

    for (size_t i = 0; i + 1 < regions.size(); i++) {
      addr_t gap_start = (regions[i].start + regions[i].size + page_mask) & ~page_mask;
      addr_t gap_end = regions[i + 1].start & ~page_mask;

      if (gap_start < min_page)
        gap_start = min_page;
      if (gap_end > max_page)
        gap_end = max_page;
      if (gap_end <= gap_start || (gap_end - gap_start) < unused_arena_size)
        continue;

      addr_t max_candidate = gap_end - (addr_t)unused_arena_size;
      addr_t candidate = 0;
      if (pos <= gap_start) {
        candidate = gap_start;
      } else if (pos >= max_candidate) {
        candidate = max_candidate;
      } else {
        candidate = pos & ~page_mask;
      }

      addr_t dist = (candidate >= pos) ? (candidate - pos) : (pos - candidate);
      if (has_prev_failure &&
          (dist < last_failed_dist || (dist == last_failed_dist && candidate <= last_failed_addr))) {
        continue;
      }

      if (dist < best_dist || (dist == best_dist && candidate < best_addr)) {
        best_dist = dist;
        best_addr = candidate;
      }
    }

    if (best_addr == 0)
      return nullptr;

    if (OSMemory::Allocate(unused_arena_size, kNoAccess, (void *)best_addr) != nullptr) {
      unused_arena_addr = best_addr;
      break;
    }

    has_prev_failure = true;
    last_failed_dist = best_dist;
    last_failed_addr = best_addr;
  }

  if (!unused_arena_addr) {
    ERROR_LOG("[near memory allocator] allocate fixed page failed");
    return nullptr;
  }

  auto register_near_arena = [&](addr_t arena_addr, size_t arena_size) -> MemoryArena * {
    MemoryArena *arena = nullptr;
    if (executable) {
      arena = new CodeMemoryArena(arena_addr, arena_size);
      default_allocator->code_arenas.push_back(arena);
    } else {
      arena = new DataMemoryArena(arena_addr, arena_size);
      default_allocator->data_arenas.push_back(arena);
    }
    OSMemory::SetPermission((void *)arena->addr, arena->size, executable ? kReadExecute : kReadWrite);
    return arena;
  };

  auto unused_arena = register_near_arena(unused_arena_addr, unused_arena_size);
  auto block = unused_arena->allocMemBlock(size);
  return block;
}

MemBlock *NearMemoryAllocator::allocateNearBlock(uint32_t size, addr_t pos, size_t search_range, bool executable) {
  MemBlock *result = nullptr;
  result = allocateNearBlockFromDefaultAllocator(size, pos, search_range, executable);
  if (!result) {
    result = allocateNearBlockFromUnusedRegion(size, pos, search_range, executable);
  }

  if (!result) {
    ERROR_LOG("[near memory allocator] allocate near block failed (%p, %p, %p)", size, pos, search_range);
  }
  return result;
}

uint8_t *NearMemoryAllocator::allocateNearExecMemory(uint32_t size, addr_t pos, size_t search_range) {
  auto block = allocateNearBlock(size, pos, search_range, true);
  if (!block)
    return nullptr;

  DLOG(0, "[near memory allocator] allocate exec memory at: %p, size: %p", block->addr, block->size);
  return (uint8_t *)block->addr;
}

uint8_t *NearMemoryAllocator::allocateNearExecMemory(uint8_t *buffer, uint32_t buffer_size, addr_t pos,
                                                     size_t search_range) {
  auto mem = allocateNearExecMemory(buffer_size, pos, search_range);
  auto ret = DobbyCodePatch(mem, buffer, buffer_size);
  CHECK_EQ(ret, kMemoryOperationSuccess);
  return mem;
}

uint8_t *NearMemoryAllocator::allocateNearDataMemory(uint32_t size, addr_t pos, size_t search_range) {
  auto block = allocateNearBlock(size, pos, search_range, false);
  if (!block)
    return nullptr;

  DLOG(0, "[near memory allocator] allocate data memory at: %p, size: %p", block->addr, block->size);
  return (uint8_t *)block->addr;
}

uint8_t *NearMemoryAllocator::allocateNearDataMemory(uint8_t *buffer, uint32_t buffer_size, addr_t pos,
                                                     size_t search_range) {
  auto mem = allocateNearExecMemory(buffer_size, pos, search_range);
  memcpy(mem, buffer, buffer_size);
  return mem;
}
