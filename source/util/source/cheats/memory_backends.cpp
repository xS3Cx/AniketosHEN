#include <onion/log.h>
#include <onion/proc_dmap.h>
#include "cheats/i_memory_backend.hpp"

#include <cerrno>
#include <cstring>
#include <sys/mman.h>

#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#include "pt.h"
#include "util_platform.h"


namespace onion::cheats {
namespace {

constexpr uint64_t kPageSize = 0x4000ULL;

inline uint64_t pageAlignDown(uint64_t v) {
  return v & ~(kPageSize - 1ULL);
}
inline uint64_t pageAlignUp(uint64_t v) {
  return (v + kPageSize - 1ULL) & ~(kPageSize - 1ULL);
}

int mapCodeCaveCommon(pid_t pid, uint64_t addr, size_t len) {
  const uint64_t page_start = pageAlignDown(addr);
  const uint64_t page_end = pageAlignUp(addr + len);
  const size_t page_len = static_cast<size_t>(page_end - page_start);

  if (pt_attach_proc(pid) < 0) {
    LOG_ERROR("[Cheat] code cave attach failed pid=%d errno=%d", pid,
                 errno);
    return -1;
  }

  const intptr_t mapped =
      pt_mmap(pid, static_cast<intptr_t>(page_start), page_len,
              PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  if (mapped != static_cast<intptr_t>(page_start)) {
    LOG_ERROR("[Cheat] code cave mmap failed page=0x%llx ret=0x%llx",
                 (unsigned long long)page_start, (unsigned long long)mapped);
    pt_detach_proc(pid, 0);
    return -1;
  }

  if (kernel_mprotect(pid, page_start, page_len,
                      PROT_READ | PROT_WRITE | PROT_EXEC) < 0) {
    LOG_ERROR("[Cheat] code cave mprotect failed page=0x%llx",
                 (unsigned long long)page_start);
    pt_detach_proc(pid, 0);
    return -1;
  }

  pt_detach_proc(pid, 0);
  return 0;
}

/* Non-faulting XOM probe. mdbg_copyout is the one memory primitive that does
 * not fault on an enforced execute-only page -- it simply leaves the
 * destination buffer untouched. Two independent sentinel fills rule out the
 * rare case of real code bytes equalling a single sentinel pattern. Returns
 * true if .text at addr is actually readable (decrypted/FSELF dump, or retail
 * code with kstuff noxo live), false if it is enforced execute-only, in which
 * case a kernel-direct-map read/write would SYSTEM_XO_VIOLATION / kernel-panic
 * the console. */
bool execReadableMdbg(pid_t pid, uint64_t addr) {
  uint8_t a[16], b[16];

  std::memset(a, 0xA5, sizeof(a));
  mdbg_copyout(pid, static_cast<intptr_t>(addr), a, sizeof(a));
  for (size_t i = 0; i < sizeof(a); ++i)
    if (a[i] != 0xA5)
      return true;

  std::memset(b, 0x5A, sizeof(b));
  mdbg_copyout(pid, static_cast<intptr_t>(addr), b, sizeof(b));
  for (size_t i = 0; i < sizeof(b); ++i)
    if (b[i] != 0x5A)
      return true;

  return false; /* untouched under both sentinels -> enforced XOM */
}

class MdbgBackend final : public IMemoryBackend {
public:
  int read(pid_t pid, uint64_t addr, void *buf, size_t len) override {
    return mdbg_copyout(pid, static_cast<intptr_t>(addr), buf, len);
  }
  int write(pid_t pid, uint64_t addr, const void *buf, size_t len) override {
    return mdbg_copyin(pid, buf, static_cast<intptr_t>(addr), len);
  }
  int mapCodeCave(pid_t pid, uint64_t addr, size_t len) override {
    return mapCodeCaveCommon(pid, addr, len);
  }
};

class KdirectBackend final : public IMemoryBackend {
public:
  int read(pid_t pid, uint64_t addr, void *buf, size_t len) override {
    return onion_proc_copyout(pid, addr, buf, len);
  }
  int write(pid_t pid, uint64_t addr, const void *buf, size_t len) override {
    return onion_proc_copyin(pid, addr, buf, len);
  }
  int mapCodeCave(pid_t pid, uint64_t addr, size_t len) override {
    return mapCodeCaveCommon(pid, addr, len);
  }
  bool execReadable(pid_t pid, uint64_t addr) override {
    /* DMAP read/write of enforced execute-only .text kernel-panics; gate on the
     * non-faulting mdbg probe so the applier can refuse instead. */
    return execReadableMdbg(pid, addr);
  }
};

} // namespace

std::unique_ptr<IMemoryBackend> MemoryBackendFactory::create(uint32_t fw_major) {
  if (fw_major >= 0x840) {
    return std::make_unique<KdirectBackend>();
  }
  return std::make_unique<MdbgBackend>();
}

} // namespace onion::cheats
