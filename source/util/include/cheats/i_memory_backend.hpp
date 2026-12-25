#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <sys/types.h>

namespace onion::cheats {

/** Strategy: remote process memory access for patch apply. */
class IMemoryBackend {
public:
  virtual ~IMemoryBackend() = default;

  virtual int read(pid_t pid, uint64_t addr, void *buf, size_t len) = 0;
  virtual int write(pid_t pid, uint64_t addr, const void *buf, size_t len) = 0;
  virtual int mapCodeCave(pid_t pid, uint64_t addr, size_t len) = 0;

  /**
   * Non-faulting probe: is executable memory at @p addr safe to read/write?
   *
   * Default is true. The kernel-direct-map backend overrides this to detect
   * enforced eXecute-Only Memory (retail game .text on FW 14.xx when
   * kstuff/noxo is not active): there, read()/write() go through the kernel
   * direct map and any access to the execute-only page raises
   * SYSTEM_XO_VIOLATION and instantly kernel-panics the console (CE-118528-5).
   * Callers must consult this before touching code memory so they can refuse
   * instead of panicking.
   */
  virtual bool execReadable(pid_t pid, uint64_t addr) {
    (void)pid;
    (void)addr;
    return true;
  }
};

class MemoryBackendFactory {
public:
  /** Pick backend from Prospero FW major (util_system_fw_major). */
  static std::unique_ptr<IMemoryBackend> create(uint32_t fw_major);
};

} // namespace onion::cheats
