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

#pragma once

#include <memory_resource>
#include <stdint.h> // for uint64_t, uint8_t

#include <cassert> // for assert macro
#include <concepts>
#include <cstdint>
#include <cstdlib>   // for free, malloc, size_t
#include <exception> // for type_info
#include <expected>  // for std::expected
#include <iostream>        // for endl, basic_ostream, cerr
#include <limits>          // for numeric_limits
#include <new>             // for operator new, bad_alloc
#include <source_location> // for source_location, current
#include <string>          // for allocator, operator<<, string
#include <type_traits>     // for false_type, is_standard_layout
#include <typeinfo>        // for bad_cast, type_info
#include <unordered_map>   // for polymorphic_allocator
#include <utility>         // for exchange, forward
#include <variant>

#include "arena/align.hpp"       // for AlignUpTo
#include "arena/arenahelper.hpp" // for ArenaHelper

#ifndef Assert
#define Assert(cond, msg) assert((cond) && msg) // NOLINT
#endif

namespace arena {

using align::AlignUpTo;
using ::std::size_t;
using ::std::type_info;
using std::pmr::memory_resource;

/*
 * ArenaError enum for std::expected error types.
 * Provides rich error information instead of just nullptr.
 */
enum class ArenaError : uint8_t {
  AllocationFailed,   // allocation or object construction ran out of memory
  OverflowDetected,   // size calculation overflow
  CleanupFailed,      // cleanup registration failed
  ResourceInitFailed, // memory_resource creation failed
};

/*
 * Expected<T> alias for Arena operations.
 * Enables monadic error handling with and_then/transform/or_else.
 */
template <typename T> using Expected = std::expected<T, ArenaError>;

[[nodiscard]] auto format_create_array_overflow(uint64_t num, const char *type_name, uint64_t type_size)
    -> std::string;

inline void default_logger_func(const std::string &output) {
  std::cerr << output << std::endl;
}

/*
 * CleanupNode class store the cleanup closure in 128bits.
 * element store the obj.
 * cleanup store the destructor ptr.
 */
struct CleanupNode {
  void *element;
  void (*cleanup)(void *);
};

inline constexpr uint64_t kByteSize = 8;
inline constexpr uint64_t kInt256Size = 32;
inline constexpr uint64_t kByteSizeMask = kByteSize - 1;
static constexpr uint64_t kCleanupNodeSize =
    AlignUpTo<kByteSize>(static_cast<uint64_t>(sizeof(arena::CleanupNode)));

/*
 * destructor closure of type T
 */
template <typename T> void arena_destruct_object(void *obj) noexcept {
  reinterpret_cast<T *>(obj)->~T();
}

/*
 * delete closure of type T
 */
template <typename T> void arena_delete_object(void *obj) noexcept {
  delete reinterpret_cast<T *>(obj);
}

inline constexpr uint64_t kKiloByte = 1024;
inline constexpr uint64_t kMegaByte = 1024 * 1024;

/*
 * Creatable concept requires the T is simple enough, or has Tags
 * otherwise it is a pmr container.
 */
template <typename T>
concept Creatable =
    Constructable<T> ||
    (std::is_standard_layout<T>::value && std::is_trivial<T>::value) ||
    std::is_constructible_v<T, std::pmr::polymorphic_allocator<T>>;

/*
 * TriviallyDestructible concept requires T just has default destructor.
 */
template <typename T>
concept TriviallyDestructible = std::is_trivially_destructible<T>::value;

enum class ArenaContainStatus : uint8_t {
  NotContain = 0,
  BlockHeader,
  BlockCleanup,
  BlockUsed,
  BlockUnUsed,
};
/*
 * Arena is a session-ware allocator implementation,
 * it can be used to allocate memory blocks and de-allocate them in a single
 * call.
 *
 * Arena can make data-locality good as a c program.
 * Arena make sure the memory allocation will always be aligned.
 *
 * Arena support std::pmr namespace through memory_resource.
 *
 *
 * NOTICE:
 * Arena is not the best choice in everytime.
 * Arena will waste memory because of alignment;
 * Arena will allocate a large memory-block is a single allocation, and the
 * block will not be give back to system pool until Arena's destruction. A
 * long-life-cycle Arena will make the system bearing memory starve, be care of
 * the Arena's life-cycle.
 *
 * Arena could be reused without destruction, just reset is ok, it will remain
 * the first block and deallocate the followings.
 */
class Arena {
public:
  // make sure Arena can not be copyable
  Arena(const Arena &) = delete;
  auto operator=(const Arena &) -> Arena & = delete;

  [[gnu::always_inline]] inline Arena(Arena &&other) noexcept
      : _options(other._options),
        _last_block(std::exchange(other._last_block, nullptr)),
        _resource(std::exchange(other._resource, nullptr)),
        _cookie(std::exchange(other._cookie, nullptr)),
        _space_allocated(std::exchange(other._space_allocated, 0)) {
    // Fix: update resource's arena pointer to point to this (the new Arena)
    if (_resource != nullptr) {
      _resource->set_arena(this);
    }
  }
  auto operator=(Arena &&) noexcept -> Arena & = delete;

  /*
   * Arena Options class for the Arena class' configuration.
   * the Options' parameters should be tune by the OS/CPU special features, and
   * the App's scenarios. only use size is align to pagesize in your
   * environment.
   */
  struct Options {
    // normal_block_size should match normal page of the OS.
    uint64_t normal_block_size;

    // huge_block_size should match big memory page of the OS.
    uint64_t huge_block_size;

    // suggested block-size, it should match your most recently memory usage.
    uint64_t suggested_init_block_size;

    // A Function pointer to an alloc method for the new block in the Arena.
    void *(*block_alloc)(std::size_t){nullptr};

    // A Function pointer to a dealloc method for the blocks in the Arena.
    void (*block_dealloc)(void *){nullptr};

    void (*logger_func)(const std::string &){nullptr};

    // Arena hooked functions
    // Hooks for adding external functionality.
    // Init hook may return a pointer to a cookie to be stored in the arena.
    // reset and destruction hooks will then be called with the same cookie =
    // delete pointer. This allows us to save an external object per arena
    // instance and use it on the other hooks (Note: It is just as legal for
    // init to return NULL and not use the cookie feature). on_arena_reset and
    // on_arena_destruction also receive the space used in the arena just before
    // the reset.
    void *(*on_arena_init)(Arena *arena,
                           const std::source_location &loc){nullptr};
    void (*on_arena_reset)(Arena *arena, void *cookie, uint64_t space_used,
                           uint64_t space_wasted){nullptr};
    void (*on_arena_allocation)(const type_info *alloc_type,
                                uint64_t alloc_size, void *cookie){nullptr};
    void (*on_arena_newblock)(uint64_t blk_num, uint64_t blk_size,
                              void *cookie){nullptr};
    void *(*on_arena_destruction)(Arena *arena, void *cookie,
                                  uint64_t space_used,
                                  uint64_t space_wasted){nullptr};

    /*
     * A simplest function to get Options.
     * just for testing or examples,
     */
    [[nodiscard, gnu::always_inline]] inline static auto GetDefaultOptions()
        -> Options {
      return {
          .normal_block_size = 4 * kKiloByte,
          .huge_block_size = 2 * kMegaByte,
          .suggested_init_block_size = 4 * kKiloByte,
          .block_alloc = &std::malloc,
          .block_dealloc = &std::free,
          .logger_func = &default_logger_func,
      };
    }

    [[nodiscard, gnu::always_inline]] inline static constexpr auto
    EmptyOptions() -> Options {
      return {};
    }

    // Monadic builder-style setters
    [[nodiscard]] constexpr auto NormalBlockSize(uint64_t v) && -> Options {
      normal_block_size = v;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto HugeBlockSize(uint64_t v) && -> Options {
      huge_block_size = v;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto InitBlockSize(uint64_t v) && -> Options {
      suggested_init_block_size = v;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto Alloc(void *(*f)(std::size_t)) && -> Options {
      block_alloc = f;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto Dealloc(void (*f)(void *)) && -> Options {
      block_dealloc = f;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto
    Logger(void (*f)(const std::string &)) && -> Options {
      logger_func = f;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto
    OnInit(void *(*f)(Arena *, const std::source_location &)) && -> Options {
      on_arena_init = f;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto OnReset(void (*f)(Arena *, void *, uint64_t,
                                                   uint64_t)) && -> Options {
      on_arena_reset = f;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto
    OnAllocation(void (*f)(const type_info *, uint64_t, void *)) && -> Options {
      on_arena_allocation = f;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto OnNewblock(void (*f)(uint64_t, uint64_t,
                                                      void *)) && -> Options {
      on_arena_newblock = f;
      return std::move(*this);
    }

    [[nodiscard]] constexpr auto OnDestruction(
        void *(*f)(Arena *, void *, uint64_t, uint64_t)) && -> Options {
      on_arena_destruction = f;
      return std::move(*this);
    }
  }; // struct Options

  /*
   * Block struct of the memory block, it was always placement in a continuous
   * memory area. Block has a header. and Arena's a Blocks' single linked-list
   */
  class Block {
    struct Alignment {
      char *ptr;
      uint64_t alignment_waste;
    };

  public:
    Block(uint64_t size, Block *prev);

    void Reset() noexcept;

    // NOLINTNEXTLINE
    [[gnu::always_inline]] inline auto Pos() noexcept -> char * {
      return reinterpret_cast<char *>(this) + _pos;
    }

    static auto AlignPos(char *ptr, uint64_t alignment) noexcept -> Alignment;

    // NOLINTNEXTLINE
    [[gnu::always_inline]] inline auto CleanupPos() noexcept -> char * {
      return reinterpret_cast<char *>(this) + _limit; // NOLINT
    }

    /**
     * @brief alloc the memory in the block.
     * @notice alloc will not promise the Block has enough space for the alloc
     * @param size, aligned to 8 in outter function.
     * @param alignment
     * @return char* as the new memory address.
     */
    auto alloc(uint64_t size, uint64_t alignment = kByteSize) noexcept
        -> char * {
      Assert(
          has_enough_space(size, alignment),
          "Block::alloc should make sure has enough space to alloc"); // NOLINT
      char *ptr = Pos();
      auto [aligned_ptr, alignment_waste] = AlignPos(ptr, alignment);
      _pos += (size + alignment_waste);
      return aligned_ptr;
    }

    [[gnu::always_inline]] inline auto alloc_cleanup() noexcept -> char * {
      Assert(
          _pos + kCleanupNodeSize <= _limit,
          "alloc_cleanup should make sure has enough space less rest space"); // NOLINT
      _limit -= kCleanupNodeSize;
      return CleanupPos();
    }

    [[gnu::always_inline]] inline void
    register_cleanup(void *obj, void (*cleanup)(void *)) noexcept {
      auto *ptr = alloc_cleanup();
      new (ptr) CleanupNode{obj, cleanup};
    }

    [[gnu::always_inline, nodiscard]] inline auto prev() const noexcept
        -> Block * {
      return _prev;
    }

    [[gnu::always_inline, nodiscard]] inline auto size() const noexcept
        -> uint64_t {
      return _size;
    }

    [[gnu::always_inline, nodiscard]] inline auto limit() const noexcept
        -> uint64_t {
      return _limit;
    }

    [[gnu::always_inline, nodiscard]] inline auto pos() const noexcept
        -> uint64_t {
      return _pos;
    }

    [[nodiscard, gnu::always_inline]] inline auto remain() const noexcept
        -> uint64_t {
      Assert(_limit >= _pos, "remain should be ge than 0"); // NOLINT
      return _limit - _pos;
    }

    [[nodiscard, gnu::always_inline]] inline auto
    has_enough_space(uint64_t size, uint64_t alignment) -> bool {
      auto [_, alignment_waste] = AlignPos(Pos(), alignment);
      const uint64_t avail = remain();
      return alignment_waste <= avail && size <= avail - alignment_waste;
    }

    void run_cleanups() noexcept {
      // NOLINTNEXTLINE
      auto *node = reinterpret_cast<CleanupNode *>(
          reinterpret_cast<char *>(this) + _limit);
      // NOLINTNEXTLINE
      auto *last = reinterpret_cast<CleanupNode *>(
          reinterpret_cast<char *>(this) + _size);

      // NOLINTNEXTLINE
      for (; node < last; ++node) {
        node->cleanup(node->element);
      }
      // Cleanup nodes are one-shot; this also prevents Reset from running them
      // again after Arena has already cleaned every block.
      _limit = _size;
    }

    [[nodiscard, gnu::always_inline]] inline auto cleanups() const noexcept
        -> uint64_t {
      uint64_t space = _size - _limit;
      Assert(space % kCleanupNodeSize == 0,
             "cleanups space should aligned to sizeof (CleanupNode)"); // NOLINT
      return space / kCleanupNodeSize;
    }

  private:
    Block *_prev;
    uint64_t _pos;
    uint64_t _size;  // the size of the block
    uint64_t _limit; // the limit can be use for Create
  };

  class memory_resource : public std::pmr::memory_resource {
  public:
    explicit memory_resource(Arena *arena) : _arena(arena) {
      Assert(arena != nullptr,
             "memory_resource should make sure arena is not nullptr");
    }; // NOLINT

    // Allow updating arena pointer after move
    void set_arena(Arena *arena) noexcept { _arena = arena; }
    [[nodiscard]] auto get_arena() const -> Arena * { return _arena; }

  protected:
    auto do_allocate(size_t bytes, size_t alignment) -> void * override {
      auto result = _arena->allocateAligned(
          bytes, std::max<uint64_t>(kByteSize, alignment));
      if (!result) [[unlikely]] {
        throw std::bad_alloc();
      }
      return static_cast<void *>(*result);
    }

    void do_deallocate([[maybe_unused]] void * /*unused*/,
                       [[maybe_unused]] size_t /*unused*/,
                       [[maybe_unused]] size_t /*unused*/) noexcept override {};

    [[nodiscard]] auto
    do_is_equal(const std::pmr::memory_resource &_other) const noexcept
        -> bool override {
      const auto *other = dynamic_cast<const memory_resource *>(&_other);
      return other != nullptr && _arena == other->_arena;
    }

  private:
    Arena *_arena;
  };

  /*
   * Factory function for creating Arena with error handling.
   * Returns Expected<Arena> for monadic error handling.
   * This is the preferred way to create an Arena.
   */
  [[nodiscard]] static auto Make(Options opts,
                                 const std::source_location &loc =
                                     std::source_location::current()) noexcept
      -> Expected<Arena> {
    Arena arena(std::move(opts), loc);
    if (arena._resource == nullptr) {
      return std::unexpected(ArenaError::ResourceInitFailed);
    }
    return arena;
  }

  /*
   * Arena constructor copy version, copy the Options content to Arena
   * @deprecated Use Arena::Make() for proper error handling.
   */
  explicit Arena(const Options &ops)
      : _options(ops), _last_block(nullptr), _cookie(nullptr),
        _space_allocated(0ULL) {
    (void)init(std::source_location::current());
  }

  /*
   * Arena constructor move version, just support eXpire Options object.
   * @deprecated Use Arena::Make() for proper error handling.
   */
  explicit Arena(Options &&ops) noexcept
      : _options(ops), _last_block(nullptr), _cookie(nullptr),
        _space_allocated(0ULL) {
    (void)init(std::source_location::current());
  }

  /*
   * destructor of Arena will delete resource ptr.
   * and free_all_blocks of the Arena.
   */
  ~Arena() {
    // free blocks
    uint64_t all_waste_space = free_all_blocks();
    // make sure the on_arena_destruction was not free.
    if (_options.on_arena_destruction != nullptr) [[unlikely]] {
      _options.on_arena_destruction(this, _cookie, _space_allocated,
                                    all_waste_space);
    }
    delete _resource;
  }

  /*
   * Own function is used to control the memory and object outside of Arena.
   * this function just register the destructor to the Arena, to make sure the
   * Object owned has same life-cycle as the Arena object.
   * Returns Expected<void> for monadic error handling.
   */
  template <NonConstructable T>
  [[gnu::noinline]] auto Own(T *obj) noexcept -> Expected<void> {
    return addCleanup(obj, &arena_delete_object<T>);
  }

  /*
   * Reset the Arena's internal status.
   * it will free all blocks except the first.
   * and reset all status of the Arena object.
   * After Reset, Arena can be used as the new Arena Object.
   */
  inline auto Reset() noexcept -> uint64_t {
    if (_last_block == nullptr) {
      if (_options.on_arena_reset != nullptr) [[unlikely]] {
        _options.on_arena_reset(this, _cookie, 0, 0);
      }
      return 0;
    }
    // free all blocks except the first block
    uint64_t all_waste_space = free_blocks_except_head();
    if (_options.on_arena_reset != nullptr) [[unlikely]] {
      _options.on_arena_reset(this, _cookie, _space_allocated, all_waste_space);
    }
    // reset all internal status.
    uint64_t reset_size = _space_allocated;
    _space_allocated = _last_block->size();
    _last_block->Reset();
    return reset_size;
  }

  /*
   * SpaceAllocated() return the Arena totally owned memory.
   */
  [[nodiscard, gnu::always_inline]] inline auto SpaceAllocated() const noexcept
      -> uint64_t {
    return _space_allocated;
  }

  /*
   * get remaining size of the last_block.
   * caller can use is function to test whether the Arena will allocate a new
   * block.
   */
  [[nodiscard, gnu::always_inline]] inline auto SpaceRemains() const noexcept
      -> uint64_t {
    return _last_block == nullptr ? 0ULL : _last_block->remain();
  }

  /*
   * Create by the Arena, and register cleanup function if needed
   * always allocating in the arena memory
   * the type T should is Creatable
   * Returns Expected<T*> for monadic error handling.
   */
  template <Creatable T, typename... Args>
  [[nodiscard]] auto Create(Args &&...args) noexcept -> Expected<T *> {
    try {
      return allocateAligned(sizeof(T),
                             std::max<uint64_t>(kByteSize, alignof(T)))
          .transform([&, this](char *ptr) {
            Construct<T>(ptr, *this, std::forward<Args>(args)...);
            return reinterpret_cast<T *>(ptr);
          })
          .and_then([&, this](T *result) -> Expected<T *> {
            return RegisterDestructor<T>(result).transform([&, this, result]() {
              if (_options.on_arena_allocation != nullptr) [[unlikely]] {
                _options.on_arena_allocation(&typeid(T), sizeof(T), _cookie);
              }
              return result;
            });
          });
    } catch (const std::bad_alloc &) {
      return std::unexpected(ArenaError::AllocationFailed);
    }
  }

  /*
   * Create Array of Objects with num length.
   * T should be Creatable, and TriviallyDestructible.
   * because CreateArray do not RegisterDestructor.
   * Returns Expected<T*> for monadic error handling.
   */
  template <Creatable T>
  [[nodiscard]] auto CreateArray(uint64_t num) noexcept -> Expected<T *>
    requires TriviallyDestructible<T>
  {
    try {
      if (num > std::numeric_limits<uint64_t>::max() / sizeof(T)) {
        auto output_message =
            format_create_array_overflow(num, typeid(T).name(), sizeof(T));
        _options.logger_func(output_message);
        return std::unexpected(ArenaError::OverflowDetected);
      }
      const uint64_t size = sizeof(T) * num;
      return allocateAligned(size, std::max<uint64_t>(kByteSize, alignof(T)))
          .transform([&](char *ptr) {
            T *curr = reinterpret_cast<T *>(ptr);
            for (uint64_t i = 0; i < num; ++i) {
              Construct<T>(curr++, *this);
            }
            if (_options.on_arena_allocation != nullptr) [[unlikely]] {
              _options.on_arena_allocation(&typeid(T), size, _cookie);
            }
            return reinterpret_cast<T *>(ptr);
          });
    } catch (const std::bad_alloc &) {
      return std::unexpected(ArenaError::AllocationFailed);
    }
  }

  /*
   * Allocate a piece of aligned memory in the arena.
   * Returns Expected<char*> for monadic error handling.
   * this function is used for replacement of std::malloc.
   */
  [[nodiscard]] auto AllocateAligned(uint64_t bytes,
                                     uint64_t alignment = kByteSize) noexcept
      -> Expected<char *> {
    return allocateAligned(bytes, alignment).transform([&](char *ptr) {
      if (_options.on_arena_allocation != nullptr) [[unlikely]] {
        _options.on_arena_allocation(nullptr, bytes, _cookie);
      }
      return ptr;
    });
  }

  /*
   * Allocate a piece of aligned memory, and place a cleanup node in end of
   * block. Returns Expected<char*> for monadic error handling.
   */
  [[nodiscard]] auto
  AllocateAlignedAndAddCleanup(uint64_t bytes, void (*cleanup)(void *),
                               void *element = nullptr,
                               uint64_t alignment = kByteSize) noexcept
      -> Expected<char *> {
    return allocateAligned(bytes, alignment)
        .and_then([&, this](char *ptr) -> Expected<char *> {
          return addCleanup(element == nullptr ? ptr : element, cleanup)
              .transform([&, this, ptr]() {
                if (_options.on_arena_allocation != nullptr) [[unlikely]] {
                  _options.on_arena_allocation(nullptr, bytes, _cookie);
                }
                return ptr;
              });
        });
  }

  // Keep the address stable across moves. First use may throw std::bad_alloc.
  [[gnu::always_inline]] inline auto get_memory_resource() -> memory_resource * {
    if (_resource == nullptr) [[unlikely]] {
      _resource = new memory_resource{this};
    }
    return _resource;
  }

  /*
   * check the ptr whether be included by the Arena.
   */
  auto check(const char *ptr) -> ArenaContainStatus;

  /*
   * get all cleanup nodes, just for testing.
   */
  [[maybe_unused]] auto cleanups() -> uint64_t {
    uint64_t total = 0;
    Block *curr = _last_block;
    while (curr != nullptr) {
      total += curr->cleanups();
      curr = curr->prev();
    }
    return total;
  }

private:
  /*
   * Private constructor for Make factory.
   * Takes explicit source_location to avoid evaluation at wrong call site.
   */
  Arena(Options &&ops, const std::source_location &loc) noexcept
      : _options(ops), _last_block(nullptr), _cookie(nullptr),
        _space_allocated(0ULL) {
    (void)init(loc, true);
  }

  /*
   * init the arena
   * call the callback to monitor and metrics: this arena was inited.
   * Returns Expected<void> for monadic error handling.
   */
  [[gnu::always_inline]] inline auto
  init(const std::source_location &loc, bool eager_resource = false) noexcept
      -> Expected<void> {
    // Validate required options
    Assert(_options.block_alloc != nullptr, "block_alloc is required");
    Assert(_options.block_dealloc != nullptr, "block_dealloc is required");
    Assert(_options.normal_block_size > 0, "normal_block_size must be > 0");
    Assert(_options.huge_block_size > 0, "huge_block_size must be > 0");
    Assert(_options.suggested_init_block_size > 0,
           "suggested_init_block_size must be > 0");

    // Make reports resource failure at construction. Hooks may request PMR
    // from a noexcept path, so create it before handing the arena to them.
    if (eager_resource || _options.on_arena_init || _options.on_arena_reset ||
        _options.on_arena_destruction) {
      _resource = new (std::nothrow) memory_resource{this};
      if (_resource == nullptr) {
        return std::unexpected(ArenaError::ResourceInitFailed);
      }
    }
    if (_options.on_arena_init != nullptr) [[unlikely]] {
      _cookie = _options.on_arena_init(this, loc);
    }
    return {};
  }

  /*
   * new a block within the arena.
   * New Block while current Block has not enough memory.
   * Returns Expected<Block*> for monadic error handling.
   */
  auto newBlock(uint64_t min_bytes, Block *prev_block) noexcept
      -> Expected<Block *>;

  /*
   * internal allocate aligned impl.
   * Returns Expected<char*> for monadic error handling.
   */
  auto allocateAligned(uint64_t bytes, uint64_t alignment = kByteSize) noexcept
      -> Expected<char *>;

  /*
   * check if needed a new block
   */
  [[nodiscard, gnu::always_inline]] inline auto
  need_create_new_block(uint64_t need_bytes, uint64_t alignment) noexcept
      -> bool {
    return (_last_block == nullptr) ||
           not _last_block->has_enough_space(need_bytes, alignment);
  }

  /*
   * add A Cleanup node to current block.
   * Returns Expected<void> for monadic error handling.
   */
  [[nodiscard]] auto addCleanup(void *obj, void (*cleanup)(void *)) noexcept
      -> Expected<void> {
    auto ensure_space = [&, this]() -> Expected<void> {
      if (!need_create_new_block(kCleanupNodeSize, kByteSize)) {
        return {};
      }
      return newBlock(kCleanupNodeSize, _last_block)
          .transform([&, this](Block *block) { _last_block = block; });
    };

    return ensure_space().transform([&, this]() {
      _last_block->register_cleanup(obj, cleanup);
    });
  }

  /*
   * a thin wrapper for AlignUpTo
   */
  [[nodiscard, gnu::always_inline]] static inline auto
  align_size(uint64_t n) noexcept -> uint64_t {
    return AlignUpTo<kByteSize>(n);
  }

  template <typename T>
  [[nodiscard, gnu::always_inline]] inline auto
  RegisterDestructor(T *ptr) noexcept -> Expected<void> {
    return RegisterDestructorInternal(
        ptr, typename ArenaHelper<T>::is_destructor_skippable::type());
  }

  template <typename T>
  [[nodiscard, gnu::always_inline]] inline auto RegisterDestructorInternal(
      T * /*unused*/, ::std::true_type /*unused*/) noexcept -> Expected<void> {
    return {};
  }

  template <typename T>
  [[nodiscard, gnu::always_inline]] inline auto
  RegisterDestructorInternal(T *ptr, ::std::false_type /*unused*/) noexcept
      -> Expected<void> {
    return addCleanup(ptr, &arena_destruct_object<T>);
  }

  /*
   * free all blocks and return all remains size of all blocks that was freed.
   */
  auto free_all_blocks() noexcept -> uint64_t {
    Block *curr = _last_block;
    uint64_t remain_size = 0;

    // Preserve the pre-cleanup remain metric before consuming cleanup nodes.
    while (curr != nullptr) {
      remain_size += curr->remain();
      curr = curr->prev();
    }

    // Keep every block alive until every object cleanup has completed. A
    // destructor in an older block may refer to PMR storage in a newer block.
    for (curr = _last_block; curr != nullptr; curr = curr->prev()) {
      curr->run_cleanups();
    }

    curr = _last_block;
    while (curr != nullptr) {
      Block *prev = curr->prev();
      _options.block_dealloc(curr);
      curr = prev;
    }
    _last_block = nullptr;
    return remain_size;
  }

  /*
   * free all blocks except the first block.
   */
  auto free_blocks_except_head() noexcept -> uint64_t {
    Block *curr = _last_block;
    uint64_t remain_size = 0;

    // Capture metrics before cleanup nodes are consumed.
    while (curr != nullptr) {
      remain_size += curr->remain();
      curr = curr->prev();
    }

    // The retained head can own objects whose storage is in a discarded block,
    // so clean every block before releasing any of them.
    for (curr = _last_block; curr != nullptr; curr = curr->prev()) {
      curr->run_cleanups();
    }

    curr = _last_block;
    Assert(curr != nullptr, "curr should not be nullptr");
    while (curr->prev() != nullptr) {
      Block *prev = curr->prev();
      _options.block_dealloc(curr);
      curr = prev;
    }
    // reset the last_block_ to the first block
    _last_block = curr;
    return remain_size;
  }

  Options _options;
  Block *_last_block;
  memory_resource *_resource{nullptr};

  // should be initialized by on_arena_init
  // and should be destroyed by on_arena_destruction
  void *_cookie;

  uint64_t _space_allocated;

  static constexpr uint64_t kThresholdHuge = 4;

  friend class ArenaTestHelper;

  template <typename T, typename... Args>
  [[gnu::always_inline]] inline static auto Construct(void *ptr, Arena &arena,
                                                      Args &&...args)
      -> T * {
    // placement new make the new Object T is in the ptr-> memory.
    if constexpr (std::is_constructible_v<T, Args...,
                                          std::pmr::polymorphic_allocator<T>>) {
      return new (ptr)
          T(std::forward<Args>(args)..., arena.get_memory_resource());
    } else if constexpr (std::is_constructible_v<T, Arena &, Args...>) {
      return new (ptr) T(arena, std::forward<Args>(args)...);
    } else {
      return new (ptr) T(std::forward<Args>(args)...);
    }
  }

}; // class Arena

// the size of the Block's header.
static constexpr uint64_t kBlockHeaderSize =
    AlignUpTo<kByteSize>(static_cast<uint64_t>(sizeof(Arena::Block)));

} // namespace arena
