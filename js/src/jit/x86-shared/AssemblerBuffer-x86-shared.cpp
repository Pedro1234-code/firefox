/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/x86-shared/AssemblerBuffer-x86-shared.h"

#include "mozilla/Sprintf.h"

#if defined(GECKO_W10M) && defined(JS_CODEGEN_X64) && defined(XP_WIN)
#  include "util/WindowsWrapper.h"
extern "C" void GeckoW10mNote(const char* text);
#endif

using namespace js;
using namespace jit;

#if defined(GECKO_W10M) && defined(JS_CODEGEN_X64) && defined(XP_WIN)
// Only the final Wasm linker opts into this storage. Worker buffers still
// transfer ownership to wasm::Bytes and must use the normal allocator.
static constexpr size_t WasmScratchChunk = 4 * 1024 * 1024;
static_assert(MaxCodeBytesPerProcess % WasmScratchChunk == 0);

void x86_shared::AssemblerBufferAllocPolicy::free_(unsigned char* ptr,
                                                  size_t capacity) {
  if (wasmScratch) {
    MOZ_ALWAYS_TRUE(VirtualFree(ptr, 0, MEM_RELEASE));
    wasmScratch = false;
    return;
  }
  SystemAllocPolicy::free_(ptr, capacity);
}

bool x86_shared::AssemblerBuffer::initWasmScratch() {
  if (m_oom || !m_buffer.empty() || m_buffer.allocPolicy().wasmScratch) {
    return false;
  }
  // Reserve address space only. This temporary copy is never executable.
  auto* base = static_cast<unsigned char*>(
      VirtualAlloc(nullptr, MaxCodeBytesPerProcess, MEM_RESERVE, PAGE_NOACCESS));
  if (!base ||
      !VirtualAlloc(base, WasmScratchChunk, MEM_COMMIT, PAGE_READWRITE)) {
    const DWORD error = GetLastError();
    if (base) {
      MOZ_ALWAYS_TRUE(VirtualFree(base, 0, MEM_RELEASE));
    }
    // The heap fallback must not round a valid >1 GiB request to 2 GiB:
    // that's above MaxCodeBytesPerProcess even with ample memory available.
    m_buffer.allocPolicy().wasmHeapFallback = true;
    char note[128];
    SprintfLiteral(note, "wasm: scratch mapping failed win32=%lu", error);
    GeckoW10mNote(note);
    return false;
  }
  m_buffer.replaceRawBuffer(base, 0, WasmScratchChunk);
  m_buffer.allocPolicy().wasmScratch = true;
  return true;
}

void x86_shared::AssemblerBuffer::noteWasmScratchFailure() const {
  char note[160];
  SprintfLiteral(note, "wasm: scratch failure assembled=%zu capacity=%zu "
                       "limit=%zu mapped=%d",
                 m_buffer.length(), m_buffer.capacity(), MaxCodeBytesPerProcess,
                 int(m_buffer.allocPolicy().wasmScratch));
  GeckoW10mNote(note);
}

bool x86_shared::AssemblerBuffer::growWasmScratch(size_t required) {
  MOZ_ASSERT(m_buffer.allocPolicy().wasmScratch ||
             m_buffer.allocPolicy().wasmHeapFallback);
  MOZ_ASSERT(required > m_buffer.capacity());
  MOZ_ASSERT(required <= MaxCodeBytesPerProcess);
  const size_t capacity =
      (required + WasmScratchChunk - 1) & ~(WasmScratchChunk - 1);
  const size_t old = m_buffer.capacity();
  if (m_buffer.allocPolicy().wasmHeapFallback) {
    // Grow geometrically to avoid copying the entire buffer every 4 MiB.
    // Never change Vector's capacity until realloc succeeds.
    size_t target = old + old / 4;
    target = (target + WasmScratchChunk - 1) & ~(WasmScratchChunk - 1);
    if (target > MaxCodeBytesPerProcess) {
      target = MaxCodeBytesPerProcess;
    }
    if (target < capacity) {
      target = capacity;
    }
    const size_t length = m_buffer.length();
    auto* prior = m_buffer.extractRawBuffer();
    if (!prior) {
      auto* first = m_buffer.allocPolicy().pod_malloc<unsigned char>(target);
      if (!first) {
        return false;
      }
      memcpy(first, m_buffer.begin(), length);
      m_buffer.replaceRawBuffer(first, length, target);
      return true;
    }
    auto* next = m_buffer.allocPolicy().pod_realloc(prior, old, target);
    if (!next && target > capacity) {
      target = capacity;
      next = m_buffer.allocPolicy().pod_realloc(prior, old, target);
    }
    if (!next) {
      m_buffer.replaceRawBuffer(prior, length, old);
      return false;
    }
    m_buffer.replaceRawBuffer(next, length, target);
    return true;
  }
  if (!VirtualAlloc(m_buffer.begin() + old, capacity - old, MEM_COMMIT,
                    PAGE_READWRITE)) {
    const DWORD error = GetLastError();
    char note[160];
    SprintfLiteral(note, "wasm: scratch commit failed old=%zu required=%zu "
                         "win32=%lu", old, required, error);
    GeckoW10mNote(note);
    return false;
  }
  // Publish the larger capacity only after the entire range is writable.
  const size_t length = m_buffer.length();
  auto* base = m_buffer.extractRawBuffer();
  m_buffer.replaceRawBuffer(base, length, capacity);
  return true;
}
#endif

bool x86_shared::AssemblerBuffer::swap(
    Vector<uint8_t, 0, SystemAllocPolicy>& bytes) {
  // For now, specialize to the one use case.
  MOZ_ASSERT(bytes.empty());
#if defined(GECKO_W10M) && defined(JS_CODEGEN_X64) && defined(XP_WIN)
  if (m_buffer.allocPolicy().wasmScratch) {
    // Never transfer a VirtualAlloc allocation to SystemAllocPolicy.
    return bytes.append(m_buffer.begin(), m_buffer.end());
  }
#endif

  if (m_buffer.empty()) {
    if (bytes.capacity() > m_buffer.capacity()) {
      size_t newCapacity = bytes.capacity();
      uint8_t* newBuffer = bytes.extractRawBuffer();
      MOZ_ASSERT(newBuffer);
      m_buffer.replaceRawBuffer((unsigned char*)newBuffer, 0, newCapacity);
    }
    return true;
  }

  size_t newLength = m_buffer.length();
  size_t newCapacity = m_buffer.capacity();
  unsigned char* newBuffer = m_buffer.extractRawBuffer();

  // NB: extractRawBuffer() only returns null if the Vector is using
  // inline storage and thus a malloc would be needed. In this case,
  // just make a simple copy.
  if (!newBuffer) {
    return bytes.append(m_buffer.begin(), m_buffer.end());
  }

  bytes.replaceRawBuffer((uint8_t*)newBuffer, newLength, newCapacity);
  return true;
}

#ifdef JS_JITSPEW
void js::jit::GenericAssembler::spewVA(unsigned long currentOffset,
                                       const char* fmt, va_list va) {
  // Buffer to hold the formatted string. Note that this may contain
  // '%' characters, so do not pass it directly to printf functions.
  char buf[256];

  int i = VsprintfLiteral(buf, fmt, va);
  if (i > -1) {
    if (printer) {
      printer->printf("%06lx  %s\n", currentOffset, buf);
    }
    js::jit::JitSpew(js::jit::JitSpew_Codegen, "%06lx  %s", currentOffset, buf);
  }
}
#endif
