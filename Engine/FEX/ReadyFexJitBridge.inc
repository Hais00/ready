// SPDX-License-Identifier: MIT
// Included by the Windows side of FEX's Wine bridge for ARM64EC only.
#include <FEXCore/Utils/ReadyCodeBuffer.h>
#include <atomic>

namespace ReadyCodeBuffer {
namespace {
unixlib_handle_t Handle {};
std::atomic_bool Active {};

void Initialize() {
  if (!FEX::Windows::UnixLib::Available()) return;
  auto Name = InitUnicodeString(L"libreadyfexjit1");
  UINT64 Handles[2] {};
  if (!NtQueryVirtualMemory(NtCurrentProcess(), &Name, MemoryWineLoadUnixLibByName, Handles, sizeof(Handles), nullptr))
    Handle = Handles[1];
}

bool Call(Operation Op, Request *Args) {
  return FEX::Windows::UnixLib::UnixCallDispatcher(Handle, static_cast<uint32_t>(Op), Args) == STATUS_SUCCESS;
}
}

void *Allocate(std::size_t Size) {
  if (!Handle) return nullptr;
  Request Args{0, Size};
  if (!Call(Operation::Allocate, &Args) || !Args.Address) return nullptr;
  Active.store(true, std::memory_order_release);
  return reinterpret_cast<void *>(Args.Address);
}

void Forget(void *Base) {
  if (!Active.load(std::memory_order_acquire)) return;
  Request Args{reinterpret_cast<uintptr_t>(Base), 0};
  Call(Operation::Forget, &Args);
}

bool BeginWrite(const void *Address, std::size_t Size) {
  if (!Active.load(std::memory_order_acquire)) return false;
  Request Args{reinterpret_cast<uintptr_t>(Address), Size};
  return Call(Operation::Begin, &Args);
}

void EndWrite() {
  Call(Operation::End, nullptr);
}
}
