// SPDX-License-Identifier: MIT
// What dxvk_descriptor_heap.cpp needs from the rest of DXVK. A buffer is plain memory, and
// its address on the card is the address of that memory.
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <list>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>
#define likely(x) __builtin_expect(bool(x), 1)
#define unlikely(x) __builtin_expect(bool(x), 0)
using VkDeviceSize = uint64_t;
using VkDeviceAddress = uint64_t;
using VkMemoryPropertyFlags = uint32_t;
struct VkBuffer_T;
using VkBuffer = VkBuffer_T *;
#define VK_NULL_HANDLE nullptr
enum { VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT = 1, VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT = 2, VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT = 4,
       VK_BUFFER_USAGE_TRANSFER_DST_BIT = 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 16,
       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 1, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 2, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 4,
       VK_MEMORY_PROPERTY_HOST_CACHED_BIT = 8 };
namespace env { constexpr bool is32BitHostPlatform() { return false; } }
namespace dxvk {
  template<typename T> class Rc {
  public:
    Rc() = default;
    Rc(std::nullptr_t) { }
    Rc(T* object) : m_object(object) { if (m_object) m_object->incRef(); }
    Rc(const Rc& other) : Rc(other.m_object) { }
    Rc(Rc&& other) : m_object(std::exchange(other.m_object, nullptr)) { }
    Rc& operator = (Rc other) { std::swap(m_object, other.m_object); return *this; }
    ~Rc() { if (m_object) m_object->decRef(); }
    T* operator -> () const { return m_object; }
    T* ptr() const { return m_object; }
    explicit operator bool () const { return m_object; }
    bool operator != (const T* other) const { return m_object != other; }
  private:
    T* m_object = nullptr;
  };

  struct Logger { static void info(const std::string&) { } };
  namespace str { template<typename... Args> std::string format(const Args&...) { return std::string(); } }

  struct DxvkResourceBufferInfo { VkBuffer buffer = nullptr; VkDeviceSize offset = 0, size = 0; void* mapPtr = nullptr; VkDeviceAddress gpuAddress = 0; };
  struct DxvkBufferCreateInfo { VkDeviceSize size; uint32_t usage; const char* debugName; };

  class DxvkBuffer {
  public:
    DxvkBuffer(const DxvkBufferCreateInfo& info) : m_info(info), m_data(info.size, '\xee') { ++alive; }
    ~DxvkBuffer() { --alive; }
    void incRef() { ++m_refs; }
    void decRef() { if (!--m_refs) delete this; }
    const DxvkBufferCreateInfo& info() const { return m_info; }
    void* mapPtr(VkDeviceSize offset) { return &m_data[offset]; }
    void enableStableAddress() { }
    DxvkResourceBufferInfo getSliceInfo(VkDeviceSize offset, VkDeviceSize size) const {
      assert(offset + size <= m_data.size());
      // In the middle of a larger one, as if the allocator had put it there
      return { reinterpret_cast<VkBuffer>(const_cast<DxvkBuffer*>(this)), offset + Base, size,
        const_cast<char*>(&m_data[offset]), reinterpret_cast<uintptr_t>(&m_data[offset]) };
    }
    constexpr static VkDeviceSize Base = 1u << 20;
    static inline int alive = 0;
  private:
    int m_refs = 0;
    DxvkBufferCreateInfo m_info;
    std::vector<char> m_data;
  };

  struct DxvkDescriptor { uint64_t cookie; std::array<char, 32> descriptor; };

  class DxvkDescriptorSetLayout {
  public:
    DxvkDescriptorSetLayout(uint32_t count) : count(count) { }
    VkDeviceSize getMemorySize() const { return (count * 32u + 63u) & ~63u; }
    uint32_t count;
  };

  struct Properties { struct { VkDeviceSize minResourceHeapReservedRange = 4096, maxResourceHeapSize = 32u << 20; } extDescriptorHeap;
                      struct { VkDeviceSize maxResourceDescriptorBufferRange = 0; } extDescriptorBuffer; };
  struct PerfHints { bool useDescriptorHeapUploads = true, reuseDescriptorSets = true; };
  struct DescriptorProperties { VkDeviceSize getDescriptorSetAlignment() const { return 64; } };
  enum class DxvkStatCounter { DescriptorHeapSize, DescriptorHeapCount };

  class DxvkDevice {
  public:
    bool canUseDescriptorHeap() const { return true; }
    bool canUseDescriptorBuffer() const { return false; }
    const Properties& properties() const { return m_properties; }
    const PerfHints& perfHints() const { return m_hints; }
    DescriptorProperties getDescriptorProperties() const { return { }; }
    void addStatCtr(DxvkStatCounter, uint64_t) { }
    Rc<DxvkBuffer> createBuffer(const DxvkBufferCreateInfo& info, VkMemoryPropertyFlags) { return new DxvkBuffer(info); }
  private:
    Properties m_properties;
    PerfHints m_hints;
  };
}
// ==== test ====
// Command lists are recorded, copied to the card and run one after the other, but not in step:
// several wait while the next one is recorded, and copies overtake the draws of earlier lists.
#include "dxvk_descriptor_heap.h"

using namespace dxvk;

namespace {
  std::mt19937 rng(1);
  uint32_t pick(uint32_t n) { return rng() % n; }

  struct Draw { const char* memory; std::vector<char> expected; };

  struct List {
    std::vector<Rc<DxvkResourceDescriptorRange>> tracked;
    std::vector<DxvkDescriptorHeapUpload> uploads;
    std::vector<Draw> draws;
    bool copied = false;
  };

  struct Result { uint64_t sets = 0, written = 0, copied = 0; };

  class Player {
  public:
    explicit Player(uint32_t views) : heap(new DxvkResourceDescriptorHeap(&device)), views(views) {
      for (auto& view : this->views) renew(view);
    }

    // Same address, other contents: as when a view dies and the next one gets its memory
    void renew(DxvkDescriptor& view) {
      view.cookie = ++cookies;
      for (auto& byte : view.descriptor) byte = char(rng());
    }

    void begin() {
      list = std::make_unique<List>();
      range = heap->getRange();
      offset = range->getAllocationOffset();
      reusable = nullptr;
      list->tracked.push_back(range);
    }

    void finish(const Rc<DxvkResourceDescriptorRange>& range, VkDeviceSize offset) {
      if (!range) return;
      auto upload = range->getUpload(offset);
      if (upload.size) list->uploads.push_back(upload);
    }

    void reserve(VkDeviceSize size) {
      if (range->testAllocation(size)) return;
      finish(range, offset);
      range = heap->allocRange();
      offset = range->getAllocationOffset();
      assert(!offset);
      list->tracked.push_back(range);
    }

    // Constants have new addresses with each draw, and their set is always a new one
    void constants() {
      reserve(64);
      Draw draw = { nullptr, std::vector<char>(64) };
      for (size_t i = 0; i < 64; i += 4) reinterpret_cast<uint32_t&>(draw.expected[i]) = rng();
      auto storage = range->alloc(64);
      draw.memory = reinterpret_cast<const char*>(range->getHeapInfo().gpuAddress + storage.offset);
      std::memcpy(storage.mapPtr, draw.expected.data(), 64);
      list->draws.push_back(std::move(draw));
    }

    // As DxvkContext::updateDescriptorHeapBindings and DxvkCommandList::reuseDescriptors
    void draw(const DxvkDescriptorSetLayout& layout, const std::vector<const DxvkDescriptor*>& descriptors) {
      constants();
      reserve(layout.getMemorySize());
      auto set = heap->findSet(&layout, layout.count, descriptors.data());
      auto storage = set.storage;
      if (!set.range) {
        storage = range->alloc(layout.getMemorySize());
        assert(storage.mapPtr);
      } else {
        // Offsets count from the start of the heap that is bound
        assert(set.range->getHeapInfo().gpuAddress == range->getHeapInfo().gpuAddress && set.range != range.ptr());
        if (reusable != set.range) {
          finish(reusable, reusableOffset);
          reusable = set.range;
          reusableOffset = set.allocationOffset;
          list->tracked.push_back(reusable);
        }
      }
      Draw draw = { reinterpret_cast<const char*>(range->getHeapInfo().gpuAddress + storage.offset), { } };
      for (auto* view : descriptors) draw.expected.insert(draw.expected.end(), view->descriptor.begin(), view->descriptor.end());
      result.sets++;
      if (storage.mapPtr) {
        std::memcpy(storage.mapPtr, draw.expected.data(), draw.expected.size());
        result.written++;
      }
      list->draws.push_back(std::move(draw));
    }

    void end(uint32_t waiting) {
      finish(range, offset);
      finish(reusable, reusableOffset);
      range = reusable = nullptr;
      queue.push_back(std::move(list));
      while (queue.size() > waiting) run();
      for (auto& next : queue) {
        if (pick(2)) break;
        copy(*next);
      }
    }

    void copy(List& next) {
      if (std::exchange(next.copied, true)) return;
      for (const auto& upload : next.uploads) {
        auto source = reinterpret_cast<DxvkBuffer*>(upload.srcBuffer), target = reinterpret_cast<DxvkBuffer*>(upload.dstBuffer);
        std::memcpy(target->mapPtr(upload.dstOffset - DxvkBuffer::Base), source->mapPtr(upload.srcOffset - DxvkBuffer::Base), upload.size);
        result.copied += upload.size;
      }
    }

    void run() {
      copy(*queue.front());
      for (const auto& draw : queue.front()->draws)
        assert(!std::memcmp(draw.memory, draw.expected.data(), draw.expected.size()));
      queue.pop_front();
    }

    DxvkDevice device;
    Rc<DxvkResourceDescriptorHeap> heap;
    std::vector<DxvkDescriptor> views;
    std::unique_ptr<List> list;
    std::deque<std::unique_ptr<List>> queue;
    Rc<DxvkResourceDescriptorRange> range, reusable;
    VkDeviceSize offset = 0, reusableOffset = 0;
    uint64_t cookies = 0;
    Result result;
  };

  const std::array<DxvkDescriptorSetLayout, 5> layouts = {{ 1u, 2u, 8u, 8u, 40u }};

  // A scene: `sets` different sets, of which each list uses `draws`. Some views change with each list.
  Result play(Player& player, uint32_t sets, uint32_t draws, uint32_t lists, uint32_t waiting, uint32_t changes, bool random = false, bool small = false) {
    struct Set { const DxvkDescriptorSetLayout* layout; std::vector<const DxvkDescriptor*> views; };
    const auto make = [&](Set& set) {
      set.layout = &layouts[small ? 1 : pick(layouts.size())];
      set.views.resize(set.layout->count);
      for (auto& view : set.views) view = &player.views[pick(uint32_t(player.views.size()))];
    };
    std::vector<Set> scene(sets);
    for (auto& set : scene) make(set);
    player.result = Result();
    for (uint32_t i = 0; i < lists; i++) {
      for (uint32_t j = 0; j < changes; j++) player.renew(player.views[pick(uint32_t(player.views.size()))]);
      player.begin();
      for (uint32_t j = 0; j < draws; j++) {
        auto& set = scene[random ? pick(sets) : j % sets];
        if (random) make(set);
        player.draw(*set.layout, set.views);
      }
      player.end(waiting);
      // Lists without any views, during which nothing keeps the sets but the heap
      if (!pick(8)) {
        player.begin();
        for (uint32_t j = pick(80000); j; j--) player.constants();
        player.end(pick(2));
      }
    }
    while (!player.queue.empty()) player.run();
    return player.result;
  }
}

int main() {
  {
    Player player(4096);
    // The same sets in each list are written once, and after that nothing is copied any more.
    auto steady = play(player, 3000, 6000, 40, 3, 0);
    printf("steady: sets=%llu written=%llu copied=%llu\n", steady.sets, steady.written, steady.copied);
    assert(steady.written <= 3000 * 2);
    // Views that change take their sets with them, and no others.
    auto moving = play(player, 500, 2000, 300, 3, 4);
    printf("moving: sets=%llu written=%llu\n", moving.sets, moving.written);
    assert(moving.written < moving.sets / 10);
    // Without any set that comes back, almost all of them go the usual way at once.
    auto random = play(player, 3000, 6000, 60, 3, 16, true);
    printf("random: sets=%llu written=%llu\n", random.sets, random.written);
    assert(random.written > random.sets * 99 / 100);
    // It tries again later.
    play(player, 100, 6000, 60, 3, 0);
    auto again = play(player, 3000, 6000, 40, 3, 0);
    printf("again: sets=%llu written=%llu\n", again.sets, again.written);
    assert(again.written < again.sets / 10);
    // More sets than fit, and lists that keep several buffers in use.
    play(player, 20000, 20000, 60, 6, 0);
    play(player, 20000, 20000, 60, 6, 0, false, true);
    play(player, 9000, 30000, 60, 12, 40);
  }
  assert(!DxvkBuffer::alive);
  // Any mix, from an empty heap each time.
  for (uint32_t i = 0; i < 40; i++) {
    Player player(64 + pick(4000));
    for (uint32_t j = 0; j < 4; j++)
      play(player, 1 + pick(6000), 1 + pick(8000), 1 + pick(40), pick(10), pick(40), !pick(4), !pick(4));
  }
  assert(!DxvkBuffer::alive);
  puts("ok");
}
