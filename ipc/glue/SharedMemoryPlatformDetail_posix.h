/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef IPC_GLUE_SHAREDMEMORYPLATFORMDETAIL_POSIX_H_
#define IPC_GLUE_SHAREDMEMORYPLATFORMDETAIL_POSIX_H_

#include "mozilla/TypedEnumBits.h"
#include "mozilla/UniquePtrExtensions.h"

#include <string>
#include <tuple>

#ifdef XP_LINUX
// FIXME(jld): mozilla sysroot has SYS_memfd_create now, so maybe we don't need
// that part, *but* we have to explicitly _GNU_SOURCE to get the F_*'s from
// fcntl.h
#  include "base/linux_memfd_defs.h"
#endif

#if defined(HAVE_MEMFD_CREATE) || \
    (defined(XP_LINUX) && defined(SYS_memfd_create))
#  define CAN_HAVE_MEMFD_CREATE 1
#endif

namespace mozilla::ipc::shared_memory::detail {

#ifdef ANDROID
inline constexpr bool kHaveNamed = false;
inline constexpr bool kHaveAshmem = true;
#else
inline constexpr bool kHaveNamed = true;
inline constexpr bool kHaveAshmem = false;
#endif

void AppendNamePrefix(std::string* aStr, pid_t aPid);

enum class MemfdFeat {
  Basic = 1 << 0,
  Seals = 1 << 1,
  ExecSeal = 1 << 2,
  FutureWrite = 1 << 3,
  DupRoParent = 1 << 4,
  DupRoChild = 1 << 5,
  CanFreezeParent = FutureWrite | DupRoParent,
  CanFreezeChild = FutureWrite | DupRoChild,
};

MOZ_MAKE_ENUM_CLASS_BITWISE_OPERATORS(MemfdFeat)

#ifdef CAN_HAVE_MEMFD_CREATE
MemfdFeat MemfdProbe();
#else
inline constexpr MemfdFeat MemfdProbe() { return MemfdFeat(0); }
#endif

// Convenience methods
// (Uh, wasn't CastableTypedEnumResult supposed to not need bool casts?  Sigh.)
inline bool HaveMemfd() { return !!(MemfdProbe() & MemfdFeat::Basic); }
inline bool HaveMemfdFreezeParent() {
  return !!(MemfdProbe() & MemfdFeat::CanFreezeParent);
}
inline bool HaveMemfdFreezeChild() {
  return !!(MemfdProbe() & MemfdFeat::CanFreezeChild);
}

std::tuple<UniqueFileHandle, UniqueFileHandle> CreateNamed(size_t aSize,
                                                           bool aFreezable);
UniqueFileHandle CreateMemfd(size_t aSize, bool aFreezable);
UniqueFileHandle MemfdDupRo(const UniqueFileHandle& aMemfd);
bool MemfdSealFutureWrite(const UniqueFileHandle& aMemfd);

// TODO ashmem

}  // namespace mozilla::ipc::shared_memory::detail

#endif  // IPC_GLUE_SHAREDMEMORYPLATFORMDETAIL_POSIX_H_
