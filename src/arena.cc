/*
 * Copyright (c) 2024 ClapDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "arena/arena.hpp"

#include <algorithm>
#include <limits>

#if defined(STDB_USE_FMT_MODULE)
#ifndef ARENA_FMT_IMPORTED
#define ARENA_FMT_IMPORTED 1
import fmt;
#endif
#else
#include <fmt/format.h>
#endif

namespace arena {

/*
 * the Block's constructor,
 * and it should link to the prev Block;
 */
Arena::Block::Block(uint64_t size, Block *prev)
    : _prev(prev), _pos(kBlockHeaderSize), _size(size), _limit(size) {}

auto Arena::Block::AlignPos(char *ptr, uint64_t alignment) noexcept
    -> Arena::Block::Alignment {
  Assert(alignment >= kByteSize, "AlignPos need alignment >= 8"); // NOLINT
  Assert((alignment & (alignment - 1)) == 0,
         "AlignPos need power-of-two alignment"); // NOLINT
  auto ptr_as_int = reinterpret_cast<uint64_t>(ptr);
  auto mask = alignment - 1;
  auto aligned_int = (ptr_as_int + mask) & ~mask;
  auto forward = aligned_int - ptr_as_int;
  return {ptr + forward,
          forward}; // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
}
/*
 * will generate a new Block with a good size.
 * Returns Expected<Block*> for monadic error handling.
 */
auto Arena::newBlock(uint64_t min_bytes, Block *prev_block) noexcept
    -> Expected<Arena::Block *> {
  if (min_bytes > std::numeric_limits<uint64_t>::max() - kBlockHeaderSize) {
    auto output_message =
        fmt::format("newBlock need too many min_bytes : {}, it add "
                    "kBlockHeaderSize more than uint64_t max.",
                    min_bytes);
    if (_options.logger_func != nullptr) {
      _options.logger_func(output_message);
    }
    return std::unexpected(ArenaError::OverflowDetected);
  }

  uint64_t required_bytes = min_bytes + kBlockHeaderSize;
  uint64_t size = 0;

  // it was not called in the Arena's first chance.
  if (prev_block != nullptr) [[likely]] {
    // not the first block "New" action.
    if (required_bytes <= _options.normal_block_size) {
      size = _options.normal_block_size;
    } else if (required_bytes <= _options.huge_block_size / kThresholdHuge) {
      size = align::AlignUp(required_bytes, _options.normal_block_size);
    } else if ((required_bytes > _options.huge_block_size / kThresholdHuge) &&
               (required_bytes <= _options.huge_block_size)) {
      size = _options.huge_block_size;
    }
    // Grow the normal block sequence, without using dedicated allocations
    // or a custom first-block hint as a growth baseline.
    const auto previous = prev_block->size();
    const auto limit = _options.huge_block_size;
    if (previous >= _options.normal_block_size && previous <= limit &&
        previous % _options.normal_block_size == 0 &&
        (prev_block->prev() || previous == _options.normal_block_size)) {
      size = std::max(size, previous > limit / 2 ? limit : previous * 2);
    }
  } else {
    // the size may be insufficient than the required.
    size = _options.suggested_init_block_size;
  }

  // NOTICE: when the size will be change to required_bytes?
  // #1. larger than huge on second or older block.
  // #2. larger than suggested_init_block_size on first block.
  // on both of them, the block will be monopolized.
  //
  // if size is insufficient, make it sufficient
  size = std::max(size, required_bytes);

  // allocate the memory by the block_alloc function.
  // no AlignUpTo8 need, because
  // normal_block_size and huge_block_size should be power of 2.
  // if the size over the huge_block_size, the block will be monopolized.
  void *mem = _options.block_alloc(size);
  // if mem == nullptr, means no memory available for current os status,
  // the placement new will trigger a segment-fault
  if (mem == nullptr) [[unlikely]] {
    return std::unexpected(ArenaError::AllocationFailed);
  }

  // call the on_arena_newblock callback
  // if on_arena_newblock is nullptr, block num counting is a useless process,
  // so avoid it.
  if (_options.on_arena_newblock != nullptr) {
    // count the blk num
    uint64_t blk_num = 0;
    for (Block *prev = prev_block; prev != nullptr;
         prev = prev->prev(), ++blk_num) {
    }

    _options.on_arena_newblock(blk_num, size, _cookie);
  }

  auto *blk = new (mem) Block(size, prev_block);
  _space_allocated += size;
  return blk;
}

/*
 * Reset the status of Arena.
 */
void Arena::Block::Reset() noexcept {
  // run all cleanups first
  run_cleanups();
  _pos = kBlockHeaderSize;
  _limit = _size;
}

/*
 * allocate a piece of memory that aligned.
 * Returns Expected<char*> for monadic error handling.
 */
auto Arena::allocateAligned(uint64_t bytes, uint64_t alignment) noexcept
    -> Expected<char *> {
  if (bytes > std::numeric_limits<uint64_t>::max() - kByteSizeMask) {
    return std::unexpected(ArenaError::OverflowDetected);
  }
  const uint64_t effective_alignment = std::max<uint64_t>(kByteSize, alignment);
  Assert((effective_alignment & (effective_alignment - 1)) == 0,
         "allocateAligned requires power-of-two alignment"); // NOLINT
  uint64_t needed = align_size(bytes);

  auto ensure_space = [&, this]() -> Expected<void> {
    if (!need_create_new_block(needed, effective_alignment)) {
      return {};
    }
    // Block allocations are at least kByteSize-aligned; reserve worst-case
    // alignment slack so monopolized blocks never overflow when alignment > 16.
    const uint64_t alignment_padding = effective_alignment - kByteSize;
    if (needed > std::numeric_limits<uint64_t>::max() - alignment_padding) {
      return std::unexpected(ArenaError::OverflowDetected);
    }
    return newBlock(needed + alignment_padding, _last_block)
        .transform([&, this](Block *block) { _last_block = block; });
  };

  return ensure_space().transform([&, this]() {
    char *ptr = _last_block->alloc(needed, effective_alignment);
    Assert((reinterpret_cast<uint64_t>(ptr) & (effective_alignment - 1)) == 0,
           "alloc result should satisfy requested alignment");
    return ptr;
  });
}

auto Arena::check(const char *ptr) -> ArenaContainStatus {
  auto *block = _last_block;
  while (block != nullptr) {
    int64_t offset = ptr - reinterpret_cast<char *>(block);
    if (offset >= 0 && offset < static_cast<int64_t>(kBlockHeaderSize)) {
      return ArenaContainStatus::BlockHeader;
    }
    if (offset >= static_cast<int64_t>(kBlockHeaderSize) &&
        offset < static_cast<int64_t>(block->pos())) {
      return ArenaContainStatus::BlockUsed;
    }
    if (offset >= static_cast<int64_t>(block->pos()) &&
        offset < static_cast<int64_t>(block->limit())) {
      return ArenaContainStatus::BlockUnUsed;
    }
    if (offset >= static_cast<int64_t>(block->limit()) &&
        offset < static_cast<int64_t>(block->size())) {
      return ArenaContainStatus::BlockCleanup;
    }
    block = block->prev();
  }
  return ArenaContainStatus::NotContain;
}

} // namespace arena
