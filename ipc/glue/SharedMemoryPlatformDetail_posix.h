/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

namespace mozilla::ipc::shared_memory {

class PlatformDetail {
public:
#ifdef ANDROID
  constexpr bool kHaveNamed = false;
  constexpr bool kHaveAshmem = true;
#else
  constexpr bool kHaveNamed = true;
  constexpr bool kHaveAshmem = false;
#endif

  static void AppendNamePrefix(std::string* aStr, pid_t aPid);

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

#ifdef HAVE_MEMFD_CREATE
  static MemfdFeat MemfdProbe();
#else
  static constexpr MemfdFeat MemfdProbe() { return MemfdFeat(0); }
#endif

  // Convenience methods; these can be open-coded if more convenient.
  static bool HaveMemfd() {
    return MemfdProbe() & MemfdFeat::Basic;
  }
  static bool HaveMemfdFreezeParent() {
    return MemfdProbe() & MemfdFeat::CanFreezeParent;
  }
  static bool HaveMemfdFreezeChild() {
    return MemfdProbe() & MemfdFeat::CanFreezeChild;
  }

  static UniqueFileHandle CreateNamed(size_t aSize,
                                      UniqueFileHandle* aFrozenOpt);

  static Tuple<UniqueFileHandle, UniqueFileHandle> CreateMemfd(size_t aSize, bool aFreezable);
  static UniqueFileHandle MemfdDupRo(const UniqueFileHandle& aMemfd);
  static bool MemfdSealFutureWrite(const UniqueFileHandle& aMemfd);

  // FIXME ashmem

private:
#ifdef HAVE_MEMFD_CREATE
  static unsigned sFlags;
#endif
};

} // namespace mozilla::ipc::shared_memory
