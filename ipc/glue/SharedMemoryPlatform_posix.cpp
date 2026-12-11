/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* This source code was derived from Chromium code, and as such is also subject
 * to the [Chromium license](ipc/chromium/src/LICENSE). */

#include "SharedMemoryPlatform.h"
#include "SharedMemoryPlatformDetail_posix.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef XP_LINUX
#  include "base/linux_memfd_defs.h"
#endif
// does this get F_..._SEALS on not-Linux?

#include "mozilla/CheckedInt.h"
#include "mozilla/DebugOnly.h"
#include "mozilla/Maybe.h"
#include "mozilla/UniquePtrExtensions.h"

namespace mozilla::ipc::shared_memory {

bool ChildUsesLegacyShm(bool aFreeze) {
  auto mask = aFreeze ? detail::MemfdFeat::CanFreezeInChild : detail::MemfdFeat::Basic;

  return !(detail::MemfdProbe() & mask);
}

void AppendPosixShmPrefix(std::string* str, pid_t pid) {
  return detail::AppendNamePrefix(str, pid); // FIXME seems silly to have this wrapper
}

bool Platform::Create(MutableHandle& aHandle, size_t aSize) {
  PlatformHandle ph;
  if (detail::HaveMemfd()) {
    ph = detail::CreateMemfd(aSize);
  } else {
    std::tie(ph, std::ignore) = detail::CreateNamed(aSize, false);
  }

  if (ph) {
    aHandle.mHandle = std::move(ph);
    aHandle.SetSize(aSize);
    return true;
  }
  return false;
}

bool Platform::CreateFreezable(FreezableHandle& aHandle, size_t aSize) {
  PlatformHandle ph, fph;
  if (detail::HaveMemfdFreezeHere()) {
    ph = detail::CreateMemfd(aSize);
  } else {
    std::tie(ph, fph) = detail::CreateNamed(aSize, true);
  }

  if (ph) {
    aHandle.mHandle = std::move(ph);
    aHandle.mFrozenFile = std::move(fph);
    aHandle.SetSize(aSize);
    return true;
  }
  return false;
}

PlatformHandle Platform::CloneHandle(const PlatformHandle& aHandle) {
  auto rv = DuplicateFileHandle(aHandle);
  if (!rv) {
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning,
                "failed to duplicate file descriptor: {}", strerror(errno));
  }
  return rv;
}

bool Platform::Freeze(FreezableHandle& aHandle) {
  auto features = detail::MemfdProbe();
  if (aHandle.mFrozenFile) {
    MOZ_ASSERT(!(features & detail::MemfdFeat::CanFreezeHere));
    MOZ_ASSERT(aHandle.mHandle);
    aHandle.mHandle = std::move(aHandle.mFrozenFile);
    return true;
  }

  // FIXME: maybe this detail could move into detail?
  bool frozen = false;
  auto ph = std::move(aHandle.mHandle);
  if (features & detail::MemfdFeat::FutureWrite) {
    if (!detail::MemfdSealFutureWrite(ph)) {
      return false;
    }
    frozen = true;
  }
  if (features & detail::MemfdFeat::DupRoHere) {
    ph = detail::MemfdDupRo(ph);
    if (!ph) {
      return false;
    }
    frozen = true;
  }
  MOZ_RELEASE_ASSERT(frozen);

  aHandle.mHandle = std::move(ph);
  return true;
}

Maybe<void*> Platform::Map(const HandleBase& aHandle, uint64_t aOffset,
                           size_t aSize, void* aFixedAddress, bool aReadOnly) {
  // Don't use MAP_FIXED when a fixed_address was specified, since that can
  // replace pages that are alread mapped at that address.
  void* mem =
      mmap(aFixedAddress, aSize, PROT_READ | (aReadOnly ? 0 : PROT_WRITE),
           MAP_SHARED, aHandle.mHandle.get(), aOffset);

  if (mem == MAP_FAILED) {
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning, "call to mmap failed: {}",
                strerror(errno));
    return Nothing();
  }

  if (aFixedAddress && mem != aFixedAddress) {
    DebugOnly<bool> munmap_succeeded = munmap(mem, aSize) == 0;
    MOZ_ASSERT(munmap_succeeded, "call to munmap failed");
    return Nothing();
  }

  return Some(mem);
}

void Platform::Unmap(void* aMemory, size_t aSize) { munmap(aMemory, aSize); }

bool Platform::Protect(char* aAddr, size_t aSize, Access aAccess) {
  int flags = PROT_NONE;
  if (aAccess & AccessRead) flags |= PROT_READ;
  if (aAccess & AccessWrite) flags |= PROT_WRITE;

  return 0 == mprotect(aAddr, aSize, flags);
}

void* Platform::FindFreeAddressSpace(size_t aSize) {
#ifndef __FreeBSD__
  constexpr int flags = MAP_ANONYMOUS | MAP_NORESERVE | MAP_PRIVATE;
#else
  constexpr int flags = MAP_ANONYMOUS | MAP_PRIVATE;
#endif
  void* memory = mmap(nullptr, aSize, PROT_NONE, flags, -1, 0);
  if (memory == MAP_FAILED) {
    return nullptr;
  }
  munmap(memory, aSize);
  return memory;
}

size_t Platform::PageSize() { return sysconf(_SC_PAGESIZE); }

size_t Platform::AllocationGranularity() { return PageSize(); }

bool Platform::IsSafeToMap(const PlatformHandle& aHandle, uint64_t aSize) {
  // In general, mappings can extend beyond the end of the file; accessing that
  // part of the mapping raises SIGBUS (explicitly specified in POSIX).  This is
  // a safe crash and doesn't allow exploitation, but it can waste time for
  // bug-finding efforts, and checking should be relatively cheap.
  //
  // If we have memfd and seal support, and it's available at runtime, then
  // validate that the file size can't decrease.  Since we still support
  // versions of Linux which don't have memfd (RHEL 7, scheduled for EoL in
  // 2028-06, uses kernel 3.10), as well as Tier 3 OSes without memfd, those
  // will simply do a best-effort check of the size.
  //
  // FIXME explain the complications
#ifdef F_GET_SEALS
  if (detail::HaveMemfdSeals()) {
    static constexpr int kReqSeals = F_SEAL_SHRINK;
    int seals = fcntl(aHandle.get(), F_GET_SEALS);
    MOZ_ASSERT_IF(seals == -1, errno == EINVAL);
    // Aaaaa
    if (seals == -1 || seals == F_SEAL_SEAL) {
      if (detail::HaveMemfdFreezeInChild()) {
        MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning, "unexpected non-memfd as shm");
        return false;
      }
    } else if (~seals & kReqSeals) {
      MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning, "shm is shrinkable??");
      return false;
    }
  }
#endif

  struct stat st;
  if (fstat(aHandle.get(), &st) != 0) {
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning, "failed to fstat shm: {}",
                strerror(errno));
    return false;
  }
  CheckedInt<uint64_t> fileSize(st.st_size);
  if (!fileSize.isValid() || fileSize.value() < aSize) {
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning,
                "shm is too short ({} < {})", st.st_size, aSize);
    return false;
  }
  return true;
}

}  // namespace mozilla::ipc::shared_memory
