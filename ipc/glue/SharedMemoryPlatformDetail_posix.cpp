/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "SharedMemoryPlatform.h"
#include "SharedMemoryPlatformDetail_posix.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "base/eintr_wrapper.h"
#include "base/string_util.h"
#include "mozilla/Atomics.h"
#include "mozilla/ProfilerThreadSleep.h"
#include "nsXULAppAPI.h"  // for XRE_IsParentProcess etc.
#include "prenv.h"

#ifdef MOZ_WIDGET_GTK
#  include "mozilla/WidgetUtilsGtk.h"
#endif

#ifdef __FreeBSD__
#  include <sys/capsicum.h>
#endif

#ifdef MOZ_VALGRIND
#  include <valgrind/valgrind.h>
#endif

// FIXME: resurrect the explanatory comments from the old shared_memory code
// (The header will also need some comments, but the details can go in here
// maybe?)

#if defined(CAN_HAVE_MEMFD_CREATE) && !defined(HAVE_MEMFD_CREATE)
// Older libc versions (e.g., glibc before 2.27) don't have the
// wrapper, but we can supply our own; see `linux_memfd_defs.h`.
static int memfd_create(const char* aName, unsigned int aFlags) {
  return syscall(SYS_memfd_create, aName, aFlags);
}
#endif

namespace mozilla::ipc::shared_memory::detail {

void AppendNamePrefix(std::string* aStr, pid_t aPid) {
#ifdef ANDROID
  MOZ_ASSERT_UNREACHABLE("unsupported on this OS");
#else
  *aStr += '/';
#  ifdef MOZ_WIDGET_GTK
  // The Snap package environment doesn't provide a private /dev/shm
  // (it's used for communication with services like PulseAudio);
  // instead AppArmor is used to restrict access to it.  Anything with
  // this prefix is allowed:
  if (const char* snap = mozilla::widget::GetSnapInstanceName()) {
    StringAppendF(aStr, "snap.%s.", snap);
  }
#  endif  // MOZ_WIDGET_GTK
  // Hopefully the "implementation defined" name length limit is long
  // enough for this.
  StringAppendF(aStr, "org.mozilla.ipc.%d.", static_cast<int>(aPid));
#endif    // not ANDROID
}

#ifdef CAN_HAVE_MEMFD_CREATE
static unsigned gMemfdFlags;

auto MemfdProbe() -> MemfdFeat {
  static const MemfdFeat sRv = [] {
    MemfdFeat rv{0};
    gMemfdFlags = MFD_CLOEXEC | MFD_ALLOW_SEALING;

    if (PR_GetEnv("MOZ_SHM_NO_MEMFD")) {
      return rv;
    }

#  ifdef MOZ_VALGRIND
    // Valgrind allows memfd_create but doesn't understand F_ADD_SEALS.
    if (RUNNING_ON_VALGRIND) {
      gMemfdFlags &= ~MFD_ALLOW_SEALING;
    }
#  endif
    // Also allow opting out of seals for testing.
    if (PR_GetEnv("MOZ_SHM_NO_SEALS")) {
      gMemfdFlags &= ~MFD_ALLOW_SEALING;
    }

    // If NOEXEC_SEAL exists, try it...
#  ifdef MFD_NOEXEC_SEAL
    if (gMemfdFlags & MFD_ALLOW_SEALING) {
      gMemfdFlags |= MFD_NOEXEC_SEAL;
    }
#  endif

    mozilla::UniqueFileHandle fd(memfd_create("mozilla-ipc-test", gMemfdFlags));

    // ...and fall back if it fails.
#  ifdef MFD_NOEXEC_SEAL
    if (!fd && errno == EINVAL) {
      gMemfdFlags &= ~MFD_NOEXEC_SEAL;
      fd.reset(memfd_create("mozilla-ipc-test", gMemfdFlags));
    }
#  endif

    // No support?
    if (!fd) {
      MOZ_ASSERT(errno == ENOSYS);
      return rv;
    }

    rv |= MemfdFeat::Basic;
    if (gMemfdFlags & MFD_ALLOW_SEALING) {
      rv |= MemfdFeat::Seals;
#  ifdef MFD_NOEXEC_SEAL
      if (gMemfdFlags & MFD_NOEXEC_SEAL) {
        rv |= MemfdFeat::ExecSeal;
      }
#  endif
    }

#  ifdef F_SEAL_FUTURE_WRITE
    if (!PR_GetEnv("MOZ_SHM_OLD_MEMFD") &&
        fcntl(fd.get(), F_ADD_SEALS, F_SEAL_FUTURE_WRITE) == 0) {
      rv |= MemfdFeat::FutureWrite;
    }
#  endif

    auto procType = XRE_GetProcessType();
    UniqueFileHandle rofd;
    switch (procType) {
      case GeckoProcessType_GMPlugin:
        // unsupported
        break;
      case GeckoProcessType_Default:
        rofd = MemfdDupRo(fd);
        if (rofd) {
#  if defined(XP_LINUX) && defined(MOZ_SANDBOX)
          rv |= MemfdFeat::DupRoHere;
#  else
          rv |= MemfdFeat::DupRoHere | MemfdFeat::DupRoInChild;
#  endif
        }
        break;
      default:
#  if defined(XP_LINUX) && defined(MOZ_SANDBOX)
        /* nothing */;
#  else
        rofd = MemfdDupRo(fd);
        if (rofd) {
          rv |= MemfdFeat::DupRoHere | MemfdFeat::DupRoInChild;
        }
#  endif
    }

    return rv;
  }();
  return sRv;
}
#endif  // CAN_HAVE_MEMFD_CREATE

UniqueFileHandle MemfdDupRo(const UniqueFileHandle& aFd) {
  if (!aFd) {
    return {};
  }

#ifdef XP_LINUX
  // Linux: open procfd magic link read-only
#  ifdef MOZ_SANDBOX
  if (!XRE_IsParentProcess()) {
    MOZ_ASSERT_UNREACHABLE("parent process only");
    return {};
  }
#  endif
  std::string path = StringPrintf("/proc/self/fd/%d", int(aFd.get()));
  // procfs opens probably won't EINTR, but checking for it can't hurt
  return UniqueFileHandle(
      HANDLE_EINTR(open(path.c_str(), O_RDONLY | O_CLOEXEC)));

#elif defined(XP_FREEBSD)
  // FreeBSD: capsicum rights
  UniqueFileHandle rofd(fcntl(aFd.get(), F_DUPFD_CLOEXEC, 0));
  if (!rofd) {
    return {};
  }
  cap_rights_t rights;
  cap_rights_init(&rights, CAP_FSTAT, CAP_MMAP_R);
  if (cap_rights_limit(rofd.get(), &rights) < 0) {
    return {};
  }
  return rofd;

#else
  // unsupported OS
#  ifndef CAN_HAVE_MEMFD_CREATE
  MOZ_ASSERT_UNREACHABLE("unsupported on this OS");
#  endif
  return {};

#endif
}

UniqueFileHandle CreateMemfd(size_t aSize) {
#ifdef CAN_HAVE_MEMFD_CREATE
  UniqueFileHandle fd(memfd_create("mozilla-ipc", gMemfdFlags));
  if (!fd) {
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning,
                "failed to create memfd: {}", strerror(errno));
  }

  if (HANDLE_EINTR(ftruncate(fd.get(), ReleaseAssertedCast<off_t>(aSize))) !=
      0) {
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning,
                "ftruncate failed to set shm size: {}", strerror(errno));
    return {};
  }

  if ((MemfdProbe() & MemfdFeat::Seals) &&
      fcntl(fd.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) != 0) {
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning,
                "failed to seal size of shm: {}", strerror(errno));
    // This is best-effort and not supported for portable named shm, so don't
    // hard-fail.
  }

  return fd;

#else  // not CAN_HAVE_MEMFD_CREATE
  MOZ_ASSERT_UNREACHABLE("unsupported on this OS");
  return {};
#endif
}

bool MemfdSealFutureWrite(const UniqueFileHandle& aMemFd) {
#ifdef F_SEAL_FUTURE_WRITE
  if (MemfdProbe() & MemfdFeat::FutureWrite) {
    if (fcntl(aMemFd.get(), F_ADD_SEALS, F_SEAL_FUTURE_WRITE | F_SEAL_SEAL) ==
        0) {
      return true;
    }
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning, "failed to seal memfd: {}",
                strerror(errno));
  }
#else  // no support
  MOZ_ASSERT_UNREACHABLE("unsupported on this OS");
#endif
  return false;
}

std::tuple<UniqueFileHandle, UniqueFileHandle> CreateNamed(size_t aSize,
                                                           bool aFreezable) {
  UniqueFileHandle fd, rofd;
  std::string name;
  do {
    static mozilla::Atomic<size_t> sNameCounter;
    AppendPosixShmPrefix(&name, getpid());
    StringAppendF(&name, "%zu", sNameCounter++);
    // O_EXCL means the names being predictable shouldn't be a problem.
    fd.reset(
        HANDLE_EINTR(shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600)));
  } while (!fd && errno == EEXIST);

  if (!fd) {
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning, "failed to open shm: {}",
                strerror(errno));
    return {};
  }

  if (aFreezable) {
    rofd.reset(shm_open(name.c_str(), O_RDONLY, 0400));
    if (!rofd) {
      MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning,
                  "failed to re-open freezable shm: {}", strerror(errno));
      MOZ_ASSERT_UNREACHABLE("shouldn't happen");
      return {};
    }
  }

  if (shm_unlink(name.c_str()) != 0) {
    // This shouldn't happen, but if it does: assume the file is
    // in fact leaked, and bail out now while it's still 0-length.
    MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning, "failed to unlink shm: {}",
                strerror(errno));
    return {};
  }

  // Using posix_fallocate will ensure that there's actually space for this
  // file. Otherwise we end up with a sparse file that can give SIGBUS if we
  // run out of space while writing to it.  (This doesn't apply to memfd.)
  static constexpr auto fallocate = [](int aFd, off_t aOff, off_t aSize) {
#ifdef HAVE_POSIX_FALLOCATE
    // Avoid repeated interruptions of posix_fallocate by the profiler's
    // SIGPROF sampling signal. Indicating "thread sleep" here means we'll
    // get up to one interruption but not more. See bug 1658847 for more.
    // This has to be scoped outside the HANDLE_RV_EINTR retry loop.
    AUTO_PROFILER_THREAD_SLEEP;
    return HANDLE_RV_EINTR(posix_fallocate(aFd, aOff, aSize));
#else
    return ENOSYS;
#endif
  };

  auto size = ReleaseAssertedCast<off_t>(aSize);
  int fallocateError = fallocate(fd.get(), 0, size);
  switch (fallocateError) {
    case 0:
      return {std::move(fd), std::move(rofd)};

      // Some filesystems have trouble with posix_fallocate. For now, we must
      // fallback to ftruncate and accept the allocation failures like we do
      // without posix_fallocate.
      // See https://bugzilla.mozilla.org/show_bug.cgi?id=1618914
    case ENOSYS:
    case EOPNOTSUPP:
    case EINVAL:
    case ENODEV:
      if (HANDLE_EINTR(ftruncate(fd.get(), size)) == 0) {
        return {std::move(fd), std::move(rofd)};
      }
      MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning,
                  "failed to set shm size: {}", strerror(errno));
  }
  MOZ_LOG_FMT(gSharedMemoryLog, LogLevel::Warning,
              "failed to preallocate shm: {}", strerror(fallocateError));
  return {};
}

}  // namespace mozilla::ipc::shared_memory::detail
