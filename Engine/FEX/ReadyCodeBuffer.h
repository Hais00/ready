// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>

// Ready's ARM64EC module and the versioned Wine Unix library share this ABI.
namespace ReadyCodeBuffer {
enum class Operation : uint32_t { Allocate, Forget, Begin, End, Count };
struct Request {
  uint64_t Address;
  uint64_t Bytes;
};
static_assert(sizeof(Request) == 16);

void *Allocate(std::size_t Size);
void Forget(void *Base);
bool BeginWrite(const void *Address, std::size_t Size);
void EndWrite();

// Only hold this scope around a write by the native compiler. All returns
// must restore execution before control can reach translated instructions.
class WriteScope final {
  const bool Active;

public:
  WriteScope(const void *Address, std::size_t Size) : Active{BeginWrite(Address, Size)} {}
  WriteScope(const WriteScope &) = delete;
  WriteScope &operator=(const WriteScope &) = delete;
  ~WriteScope() {
    if (Active) EndWrite();
  }
};
}
