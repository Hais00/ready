// SPDX-License-Identifier: MIT
// shader_cache.exe write FIRST COUNT    put shaders into the cache of DXVK_SHADER_CACHE_PATH
// shader_cache.exe check FIRST COUNT    every one must come back as it was
// shader_cache.exe race KNOWN NEW       look up known shaders while new ones are written, and report the longest wait
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <thread>

#include "dxvk_shader_cache.h"
#include "dxvk_shader_ir.h"

using namespace dxvk;

namespace dxvk {
  Logger Logger::s_instance("shader_cache.log");
}

static DxvkIrShaderCreateInfo options(uint32_t n) {
  DxvkIrShaderCreateInfo info = { };
  info.options.maxUniformBufferSize = 65536u + n % 3u;
  info.flatShadingInputs = n % 5u;
  for (uint32_t i = 0u; i < n % 4u; i++) {
    dxbc_spv::ir::IoXfbInfo xfb = { };
    xfb.semanticName = "XFB" + std::to_string(n);
    xfb.semanticIndex = i;
    xfb.stride = 16u * i;
    info.xfbEntries.push_back(xfb);
  }
  return info;
}

static std::string name(uint32_t n) {
  return "VS_" + std::to_string(n) + "_0123456789abcdef";
}

static Rc<DxvkIrShader> make(uint32_t n) {
  std::mt19937 random(n);
  DxvkShaderMetadata data = { };
  data.stage = n % 2u ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
  data.specConstantMask = random();
  for (uint32_t i = 0u; i < 2u + n % 9u; i++) {
    DxvkShaderIoVar var = { };
    var.location = uint8_t(i);
    var.componentCount = uint8_t(1u + i % 4u);
    var.semanticIndex = i;
    var.semanticName = "TEXCOORD" + std::to_string(random() % 100u);
    data.inputs.add(var);
    data.outputs.add(std::move(var));
  }
  data.xfbStrides[n % 4u] = n;

  DxvkPipelineLayoutBuilder layout(data.stage);
  for (uint32_t i = 0u; i < n % 12u; i++) {
    DxvkBindingInfo binding = { };
    binding.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    binding.resourceIndex = i;
    binding.binding = i;
    binding.descriptorCount = 1u;
    DxvkShaderDescriptor descriptor(binding, data.stage);
    layout.addBindings(1u, &descriptor);
  }
  std::vector<uint8_t> ir(2000u + random() % 30000u);
  for (auto& byte : ir)
    byte = uint8_t(random());
  return new DxvkIrShader(name(n), options(n), std::move(data), std::move(layout), std::move(ir));
}

static bool same(const DxvkShaderIo& a, const DxvkShaderIo& b) {
  bool result = a.getVarCount() == b.getVarCount();
  for (uint32_t i = 0u; result && i < a.getVarCount(); i++)
    result = a.getVar(i).eq(b.getVar(i));
  return result;
}

static bool same(DxvkIrShader& a, DxvkIrShader& b) {
  auto [irA, sizeA] = a.getSerializedIr();
  auto [irB, sizeB] = b.getSerializedIr();
  auto x = a.getShaderMetadata(), y = b.getShaderMetadata();
  auto p = a.getLayout().getBindings(), q = b.getLayout().getBindings();
  return sizeA == sizeB && !std::memcmp(irA, irB, sizeA) && x.stage == y.stage && x.specConstantMask == y.specConstantMask
      && same(x.inputs, y.inputs) && same(x.outputs, y.outputs) && x.xfbStrides == y.xfbStrides
      && p.bindingCount == q.bindingCount && !std::memcmp(p.bindings, q.bindings, p.bindingCount * sizeof(*p.bindings));
}

static int fail(const char* what, uint32_t n) {
  std::printf("%s: %u\n", what, n);
  return 1;
}

int main(int argc, char** argv) {
  if (argc != 4)
    return 2;
  std::string mode = argv[1];
  uint32_t a = std::atoi(argv[2]), b = std::atoi(argv[3]);
  Rc<DxvkShaderCache> cache = DxvkShaderCache::getInstance();

  if (mode == "write") {
    for (uint32_t n = a; n < a + b; n++)
      cache->addShader(make(n));
    return 0;
  }

  if (mode == "check") {
    auto begin = std::chrono::steady_clock::now();
    cache->lookupShader("none", options(0u));
    std::chrono::duration<double, std::milli> open = std::chrono::steady_clock::now() - begin;
    for (uint32_t n = a; n < a + b; n++) {
      auto found = cache->lookupShader(name(n), options(n));
      if (!found)
        return fail("missing", n);
      if (!same(*found, *make(n)))
        return fail("different", n);
    }
    if (cache->lookupShader(name(a), options(a + 1u)))
      return fail("other options found", a);
    std::printf("SHADER_CACHE_CHECK shaders=%u open=%.1f ms\n", b, open.count());
    return 0;
  }

  // race
  std::vector<Rc<DxvkIrShader>> fresh;
  for (uint32_t n = a; n < a + b; n++)
    fresh.push_back(make(n));
  cache->lookupShader("none", options(0u));
  std::vector<double> times;
  std::atomic<bool> done = { false };
  std::atomic<uint32_t> bad = { 0u };
  std::vector<std::thread> readers;
  for (uint32_t t = 0u; t < 2u; t++) {
    readers.emplace_back([&, t] {
      std::mt19937 random(t);
      while (!done.load()) {
        uint32_t n = random() % a;
        auto info = options(n);
        auto begin = std::chrono::steady_clock::now();
        auto found = cache->lookupShader(name(n), info);
        std::chrono::duration<double, std::milli> time = std::chrono::steady_clock::now() - begin;
        if (!found || !same(*found, *make(n)))
          bad += 1u;
        if (!t)
          times.push_back(time.count());
        Sleep(1);
      }
    });
  }
  for (auto& shader : fresh)
    cache->addShader(std::move(shader));
  auto begin = std::chrono::steady_clock::now();
  while (!cache->m_writeQueue.empty())   // read without its lock: only to know when to stop
    Sleep(5);
  Sleep(200);
  done.store(true);
  for (auto& reader : readers)
    reader.join();
  std::chrono::duration<double, std::milli> total = std::chrono::steady_clock::now() - begin;
  std::sort(times.begin(), times.end());
  std::printf("SHADER_CACHE_RACE lookups=%zu wrong=%u median=%.2f p99=%.2f longest=%.2f ms, all written in %.0f ms\n",
    times.size(), bad.load(), times[times.size() / 2u], times[times.size() * 99u / 100u], times.back(), total.count());
  return bad.load() ? 1 : 0;
}
