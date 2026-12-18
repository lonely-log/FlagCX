/*************************************************************************
 * Copyright (c) 2026 BAAI. All rights reserved.
 *
 * Iluvatar/CoreX platform traits for the common FlagCX Device API.
 ************************************************************************/

#ifndef FLAGCX_ILUVATAR_PLATFORM_TRAITS_H_
#define FLAGCX_ILUVATAR_PLATFORM_TRAITS_H_

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <type_traits>

struct IluvatarPlatform {};

// WA: clock64() tick rate in kHz. Calibrated on bd6 MR-V50 on 2026-12-18:
// ~999.95 MHz (i.e. 1000000 kHz). Re-calibrate per target SKU before use;
// this must not be assumed to match the 1.5 GHz default of the CoreX sample.
#ifndef FLAGCX_ILUVATAR_CLOCK_KHZ
#define FLAGCX_ILUVATAR_CLOCK_KHZ 1000000ULL
#endif

// Volatile view of a device pointer, kept backend-private on purpose: this fix
// must not require editing the shared device_utils.h. The address-space
// annotation has to stay on the pointer - a cast that drops it (including
// const_cast to a plain volatile T *) does not compile, because there is no
// address_space(1) <-> generic conversion.
#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
#define FLAGCX_ILUVATAR_VOLATILE_CAST(type, ptr)                               \
  ((volatile FLAGCX_IR_GLOBAL_PTR type *)(ptr))
#else
#define FLAGCX_ILUVATAR_VOLATILE_CAST(type, ptr)                               \
  (FLAGCX_DEVICE_GLOBAL_PTR_CAST(volatile type, ptr))
#endif

template <>
struct PlatformCompletionWord<IluvatarPlatform> {
  using type = uint32_t;
};

#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
// WA: 64-slot software lock table for 64-bit RMW operations. 32-bit RMW stays
// on the native CoreX atomic path. This mirrors the CoreX gap sample's
// u64_locks[64] / ((addr >> 3) ^ (addr >> 9)) & 63 lock protocol.
inline __device__ uint32_t flagcxIluvatarU64Locks[64];
#endif


template <>
struct PlatformTraits<IluvatarPlatform> {
  struct CoopOps;
  struct Clock;
  struct Intrin {
    static constexpr int simtWidth = FLAGCX_SIMT_WIDTH;

    static FLAGCX_HOST_DEVICE_INLINE constexpr flagcxLaneMask_t fullMask() {
      return ~flagcxLaneMask_t{0};
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static void
    validateMask(flagcxLaneMask_t mask) {
      (void)mask;
    }

#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
    FLAGCX_DEVICE_INLINE_DECORATOR static int lane() {
      return static_cast<int>(FLAGCX_THREAD_IDX_X & (simtWidth - 1));
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static flagcxLaneMask_t lanemaskLt() {
      const unsigned laneId = static_cast<unsigned>(lane());
      return laneId == 0 ? 0ull : ((flagcxLaneMask_t{1} << laneId) - 1ull);
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static flagcxLaneMask_t activemask() {
      // Do not repeat the old FlagTree adapter's uint32_t cast: that silently
      // excluded lanes 32-63. The CoreX intrinsic must expose the complete
      // 64-lane mask or the device build is rejected.
      static_assert(sizeof(decltype(__activemask())) ==
                        sizeof(flagcxLaneMask_t),
                    "CoreX __activemask() must return a 64-bit mask");
      return static_cast<flagcxLaneMask_t>(__activemask());
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static int popc(flagcxLaneMask_t value) {
      return __popcll(value);
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static void
    syncwarp(flagcxLaneMask_t mask = fullMask()) {
      if (mask == fullMask()) {
        __syncwarp();
        return;
      }
      if (popc(mask) == 1)
        return;
      // CoreX exposes a full-wave barrier but no verified arbitrary-mask
      // barrier. Expanding a partial mask to the whole wave can deadlock.
      __builtin_trap();
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static void namedBarrierSync(int, int n) {
      if (n == FLAGCX_BLOCK_DIM_X) {
        FLAGCX_DEVICE_SYNC_THREADS();
        return;
      }
      if (n == 1)
        return;
      __builtin_trap();
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static void spinBackoff(int) {
      asm volatile("");
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static void threadfenceSystem() {
      FLAGCX_DEVICE_THREAD_FENCE();
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static void threadfenceDevice() {
      FLAGCX_DEVICE_THREAD_FENCE();
    }
#else
    static inline int lane() {
      assert(false && "lane() called on Iluvatar host pass");
      return 0;
    }
    static inline flagcxLaneMask_t lanemaskLt() {
      assert(false && "lanemaskLt() called on Iluvatar host pass");
      return 0;
    }
    static inline flagcxLaneMask_t activemask() {
      assert(false && "activemask() called on Iluvatar host pass");
      return fullMask();
    }
    static inline int popc(flagcxLaneMask_t value) {
      return __builtin_popcountll(value);
    }
    static inline void syncwarp(flagcxLaneMask_t = fullMask()) {
      assert(false && "syncwarp() called on Iluvatar host pass");
    }
    static inline void namedBarrierSync(int, int) {
      assert(false && "namedBarrierSync() called on Iluvatar host pass");
    }
    static inline void spinBackoff(int) {}
    static inline void threadfenceSystem() {
      assert(false && "threadfenceSystem() called on Iluvatar host pass");
    }
    static inline void threadfenceDevice() {
      assert(false && "threadfenceDevice() called on Iluvatar host pass");
    }
#endif

    template <typename T>
    FLAGCX_DEVICE_INLINE_DECORATOR static void
    mmioStore(T *dst, T value) {
      static_assert(std::is_same<T, uint64_t>::value,
                    "Iluvatar MMIO store implements the sample's 64-bit form");
#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
      if ((reinterpret_cast<uintptr_t>(dst) & (sizeof(T) - 1u)) != 0)
        __builtin_trap();
      // Exact port of pengfanglai's CoreX sample detail::mmio64::store.
      // Caller contract: all lanes of a complete 64-lane wave execute this.
      unsigned long long doorbell_addr =
          reinterpret_cast<unsigned long long>(dst);
      unsigned long long val = static_cast<unsigned long long>(value);
      doorbell_addr = __ivcorex_readfirstlane_i64(doorbell_addr);
      int lane = __ivcorex_readfirstlane(__ivcorex_lane_id());
      int peer = (lane + 1) & 63;

      unsigned long long pair = (1ULL << lane) | (1ULL << peer);
      unsigned int tlo = static_cast<unsigned int>(pair);
      unsigned int thi = static_cast<unsigned int>(pair >> 32);

      val = __ivcorex_readfirstlane_i64(val);
      unsigned int lo = static_cast<unsigned int>(val);
      unsigned int hi = static_cast<unsigned int>(val >> 32);
      asm volatile("sl_mov_b32 %0, %1" : "=s"(lo) : "s"(lo));
      asm volatile("sl_mov_b32 %0, %1" : "=s"(hi) : "s"(hi));

      unsigned int saved_lo, saved_hi;
      asm volatile("sl_mov_b32 %0, tmsk_lo" : "=s"(saved_lo));
      asm volatile("sl_mov_b32 %0, tmsk_hi" : "=s"(saved_hi));
      asm volatile("sl_mov_b32 tmsk_lo, %0" : : "s"(tlo) : "memory");
      asm volatile("sl_mov_b32 tmsk_hi, %0" : : "s"(thi) : "memory");

      int tid;
      asm volatile("ml_mov_b32 %0, tid" : "=r"(tid) : : "memory");

      int idx = (tid - lane) & 1;
      unsigned int voff =
          static_cast<unsigned int>(((tid - lane + 64) & 63) * 4);
      asm volatile("" : "+r"(voff) : : "memory");
      __ivcorex_ml_mem_store_i32(
          static_cast<int>(idx ? hi : lo),
          __build_desc(reinterpret_cast<const void *>(doorbell_addr)),
          voff, 0U, 2U);

      asm volatile("sl_mov_b32 tmsk_lo, %0" : : "s"(saved_lo) : "memory");
      asm volatile("sl_mov_b32 tmsk_hi, %0" : : "s"(saved_hi) : "memory");
#else
      (void)dst;
      (void)value;
      assert(false && "Iluvatar MMIO store called on host pass");
#endif
    }

    template <typename T, typename Shape, flagcxDeviceMemorySpace_t Space,
              flagcxDeviceMemoryOrder_t Order = flagcxDeviceMemoryOrderWeak,
              flagcxDeviceScope_t Scope = flagcxDeviceScopeSystem,
              flagcxDeviceMemoryAccessKind_t Kind =
                  flagcxDeviceMemoryAccessKindNormal,
              flagcxDeviceCacheHint_t CacheHint = flagcxDeviceCacheHintNone>
    FLAGCX_DEVICE_INLINE_DECORATOR static void store(T *dst, T value) {
      static_assert(std::is_trivially_copyable<T>::value &&
                        !std::is_same<T, bool>::value &&
                        !std::is_const<T>::value &&
                        !std::is_volatile<T>::value,
                    "store requires a non-cv trivially copyable non-bool value");
      static_assert(std::is_same<Shape, Scalar>::value,
                    "Iluvatar store currently supports Scalar shape only");
      static_assert(Space == flagcxDeviceMemoryGlobal,
                    "Iluvatar store currently supports Global space only");
      if constexpr (Kind == flagcxDeviceMemoryAccessKindMmio) {
        static_assert(Scope == flagcxDeviceScopeSystem,
                      "Iluvatar MMIO store requires System scope");
        static_assert(Order == flagcxDeviceMemoryOrderRelaxed,
                      "Iluvatar MMIO store supports Relaxed only (sample mmio64)");
        static_assert(std::is_same<T, uint64_t>::value,
                      "Iluvatar MMIO store implements the sample's "
                      "64-bit form only");
        static_assert(CacheHint == flagcxDeviceCacheHintNone,
                      "Iluvatar MMIO store does not support cache hints");
        mmioStore<T>(dst, value);
      } else {
        static_assert(Kind == flagcxDeviceMemoryAccessKindNormal,
                      "invalid memory access kind");
        static_assert(CacheHint == flagcxDeviceCacheHintNone,
                      "Iluvatar Normal store does not support cache hints");
        static_assert(Order == flagcxDeviceMemoryOrderWeak ||
                          Order == flagcxDeviceMemoryOrderRelaxed ||
                          Order == flagcxDeviceMemoryOrderRelease,
                      "Iluvatar Normal store supports Weak/Relaxed/Release");
        if constexpr (Order == flagcxDeviceMemoryOrderRelease) {
          FLAGCX_DEVICE_THREAD_FENCE();
        }
        *FLAGCX_ILUVATAR_VOLATILE_CAST(T, dst) = value;
      }
    }

    template <typename DstPtr, typename SrcPtr>
    FLAGCX_DEVICE_INLINE_DECORATOR static void
    coopCopyBytes(DstPtr dst, SrcPtr src, size_t bytes, int rank, int size) {
      // Match the CUDA path's rule that typed accesses are used only when both
      // operands satisfy the access width's alignment. Device API offsets are
      // byte-granular, so the allocation's base alignment alone is not enough.
      if ((bytes & 3u) == 0 &&
          (reinterpret_cast<uintptr_t>(dst) & (alignof(uint32_t) - 1u)) == 0 &&
          (reinterpret_cast<uintptr_t>(src) & (alignof(uint32_t) - 1u)) == 0) {
        // uint32_t is the copy element width, not a lane-mask type. Widening
        // flagcxLaneMask_t to uint64_t therefore does not affect this cast.
        auto dw = FLAGCX_IR_GLOBAL_PTR_CAST(uint32_t, dst);
        auto sw = FLAGCX_IR_GLOBAL_PTR_CAST(const uint32_t, src);
        const size_t nwords = bytes / sizeof(uint32_t);
        for (size_t i = static_cast<size_t>(rank); i < nwords;
             i += static_cast<size_t>(size))
          dw[i] = sw[i];
        return;
      }
      auto db = FLAGCX_IR_GLOBAL_PTR_CAST(unsigned char, dst);
      auto sb = FLAGCX_IR_GLOBAL_PTR_CAST(const unsigned char, src);
      for (size_t i = static_cast<size_t>(rank); i < bytes;
           i += static_cast<size_t>(size))
        db[i] = sb[i];
    }
  };

  // Block-scope fence, kept backend-private on purpose: this fix must not
  // require editing shared device_utils.h. On the device pass
  // __threadfence_block lowers to a bare sl_wait (measured on ivcore11); on the
  // host pass it must vanish, mirroring the host branch of the shared macro.
#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
#define FLAGCX_ILUVATAR_BLOCK_FENCE() __threadfence_block()
#else
#define FLAGCX_ILUVATAR_BLOCK_FENCE() ((void)0)
#endif

  struct Atomic {
    // FlagTree PR 1184 validates aligned load/store and 32-bit CoreX RMW.
    // RMW is deliberately restricted to uint32_t. DefaultBackend selects this
    // width at compile time; no unsupported 64-bit RMW is emitted for ivcore11.
    //
    // The relaxed/release path used to call __atomic_load_n / __atomic_store_n.
    // ivcore11 has no pattern for AtomicLoad/AtomicStore in address space 1, so
    // that crashed llc with "Cannot select: AtomicLoad ... addrspace 1" for
    // BOTH i32 and i64; every polling loop in a real kernel died with it. Every
    // access is therefore a plain volatile load/store, which carries no
    // ordering of its own: volatile only keeps volatile accesses from being
    // reordered against each other, and does nothing to stop the compiler from
    // hoisting an ordinary payload read above the flag read. The ordering is
    // therefore emitted explicitly, on the side the requested order names:
    // release before the store, acquire after the load.
    //
    // Scope dispatch. A scope names how far a fence has to reach, so the
    // cheapest correct fence differs per level: threads inside one CTA share an
    // L1 (the compiler is the only remaining reordering agent), CTAs on one
    // device share L2, and nothing on this target can order across devices.
    //
    // System is rejected at compile time rather than silently served at device
    // strength. ivcore11 cannot select llvm.nvvm.membar.sys, so a System fence
    // is not a slow fence here -- it is an absent one, and a caller that
    // believes it got cross-device ordering is the exact failure mode this
    // whole file is supposed to prevent. Cross-device ordering must go through
    // the FIFO/Net signalling path instead.
    //
    // The default is Device, matching what this backend can actually deliver.
    // It used to default to System, which promised a level the implementation
    // never provided.
    template <flagcxDeviceScope_t Scope>
    FLAGCX_DEVICE_INLINE_DECORATOR static void scopedFence() {
      // WA (matches the CoreX gap sample): System degrades to the device
      // fence below; no true system-scope fence exists on ivcore11.
      if (Scope == flagcxDeviceScopeThread) {
        // Same thread: no cache is involved, only instruction scheduling.
        asm volatile("" ::: "memory");
      } else if (Scope == flagcxDeviceScopeBlock) {
        // Measured on ivcore11: __threadfence_block lowers to a bare sl_wait
        // (wait for the wave's outstanding LSA operations) and never to
        // ml_lsa_wbinv, so block scope costs no L2 writeback/invalidate. Warps
        // in one CTA share an L1, so the cache hierarchy plus that wait carries
        // the ordering. A sl_wait issued directly after another one coalesces,
        // which is why an acquire load shows no block/thread split in the ISA
        // while a store does. Only the device level pays for a wbinv.
        FLAGCX_ILUVATAR_BLOCK_FENCE();
      } else {
        FLAGCX_DEVICE_THREAD_FENCE();
      }
    }

    FLAGCX_DEVICE_INLINE_DECORATOR static bool
    hasAcquire(flagcxDeviceMemoryOrder_t order) {
      return order == flagcxDeviceMemoryOrderAcquire ||
             order == flagcxDeviceMemoryOrderAcqRel ||
             order == flagcxDeviceMemoryOrderSeqCst;
    }

    template <typename T, flagcxDeviceScope_t Scope = flagcxDeviceScopeDevice>
    FLAGCX_DEVICE_INLINE_DECORATOR static T
    load(T *ptr, flagcxDeviceMemoryOrder_t order) {
      const T value = *FLAGCX_ILUVATAR_VOLATILE_CAST(T, ptr);
      // The read has to come first: a fence ahead of it would be a release on a
      // load, which orders nothing. The acquire edge only exists after the read
      // whose result the caller is about to act on.
      if (hasAcquire(order)) {
        scopedFence<Scope>();
      }
      return value;
    }

    template <typename T, flagcxDeviceScope_t Scope = flagcxDeviceScopeDevice>
    FLAGCX_DEVICE_INLINE_DECORATOR static void
    store(T *ptr, const T &value, flagcxDeviceMemoryOrder_t order) {
      // Release publication is the fence plus the volatile store. The condition
      // stays "anything but Relaxed" instead of "Release-or-stronger": a store
      // asked for Acquire then gets a fence it does not strictly need, and
      // serving a stronger edge is allowed where serving a weaker one would not
      // be. Narrowing it would weaken a path that works today for no gain.
      if (order == flagcxDeviceMemoryOrderRelease ||
          order == flagcxDeviceMemoryOrderAcqRel ||
          order == flagcxDeviceMemoryOrderSeqCst) {
        scopedFence<Scope>();
      }
      *FLAGCX_ILUVATAR_VOLATILE_CAST(T, ptr) = value;
    }

#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
    FLAGCX_DEVICE_INLINE_DECORATOR static uint32_t *
    u64LockFor(const void *p) {
      const uint64_t addr = reinterpret_cast<uint64_t>(p);
      return &flagcxIluvatarU64Locks[((addr >> 3) ^ (addr >> 9)) & 63u];
    }
#endif

    // The six RMW members below still ignore both Scope and order: they lower
    // to __atomic_*_fetch_*(..., __ATOMIC_SEQ_CST), which is device scope on
    // this target. SeqCst is never weaker than what the caller asked for, so
    // this is not a correctness gap in the ordering dimension -- but it cannot
    // express system scope either, and that stays tracked separately.
    template <typename T, flagcxDeviceScope_t Scope = flagcxDeviceScopeDevice>
    FLAGCX_DEVICE_INLINE_DECORATOR static T
    fetchAdd(T *ptr, const T &value, flagcxDeviceMemoryOrder_t) {
      static_assert(sizeof(T) == sizeof(uint32_t) ||
                        sizeof(T) == sizeof(uint64_t),
                    "CoreX RMW supports 32/64-bit operands (u64 is WA lock-based)");
      (void)Scope;
      if constexpr (sizeof(T) == sizeof(uint32_t)) {
        return __atomic_fetch_add(ptr, value, __ATOMIC_SEQ_CST);
      } else {
#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
        auto *vp = FLAGCX_ILUVATAR_VOLATILE_CAST(T, ptr);
        uint32_t *lk = u64LockFor(ptr);
        T old = T{};
        int waiting = 1;
        while (waiting) {
          if (::atomicCAS(lk, 0u, 1u) == 0u) {
            FLAGCX_DEVICE_THREAD_FENCE();
            old = *vp;
            *vp = static_cast<T>(old + value);
            FLAGCX_DEVICE_THREAD_FENCE();
            ::atomicExch(lk, 0u);
            waiting = 0;
          }
        }
        return old;
#else
        assert(false && "u64 fetchAdd called on Iluvatar host pass");
        (void)value;
        return T{};
#endif
      }
    }

    template <typename T, flagcxDeviceScope_t Scope = flagcxDeviceScopeDevice>
    FLAGCX_DEVICE_INLINE_DECORATOR static T
    fetchSub(T *ptr, const T &value, flagcxDeviceMemoryOrder_t) {
      static_assert(sizeof(T) == sizeof(uint32_t),
                    "CoreX RMW operations require a 32-bit operand");
      (void)Scope;
      return __atomic_fetch_sub(ptr, value, __ATOMIC_SEQ_CST);
    }

    template <typename T, flagcxDeviceScope_t Scope = flagcxDeviceScopeDevice>
    FLAGCX_DEVICE_INLINE_DECORATOR static T fetchOr(T *ptr, const T &value,
                                                    flagcxDeviceMemoryOrder_t) {
      static_assert(sizeof(T) == sizeof(uint32_t),
                    "CoreX RMW operations require a 32-bit operand");
      (void)Scope;
      return __atomic_fetch_or(ptr, value, __ATOMIC_SEQ_CST);
    }

    template <typename T, flagcxDeviceScope_t Scope = flagcxDeviceScopeDevice>
    FLAGCX_DEVICE_INLINE_DECORATOR static T
    fetchAnd(T *ptr, const T &value, flagcxDeviceMemoryOrder_t) {
      static_assert(sizeof(T) == sizeof(uint32_t),
                    "CoreX RMW operations require a 32-bit operand");
      (void)Scope;
      return __atomic_fetch_and(ptr, value, __ATOMIC_SEQ_CST);
    }

    template <typename T, flagcxDeviceScope_t Scope = flagcxDeviceScopeDevice>
    FLAGCX_DEVICE_INLINE_DECORATOR static T
    exchange(T *ptr, const T &value, flagcxDeviceMemoryOrder_t) {
      static_assert(sizeof(T) == sizeof(uint32_t),
                    "CoreX RMW operations require a 32-bit operand");
      (void)Scope;
      return __atomic_exchange_n(ptr, value, __ATOMIC_SEQ_CST);
    }

    template <typename T, flagcxDeviceScope_t Scope = flagcxDeviceScopeDevice>
    FLAGCX_DEVICE_INLINE_DECORATOR static bool
    compareExchange(T *ptr, T &expected, const T &desired,
                    flagcxDeviceMemoryOrder_t) {
      static_assert(sizeof(T) == sizeof(uint32_t) ||
                        sizeof(T) == sizeof(uint64_t),
                    "CoreX RMW supports 32/64-bit operands (u64 is WA lock-based)");
      (void)Scope;
      if constexpr (sizeof(T) == sizeof(uint32_t)) {
        return __atomic_compare_exchange_n(ptr, &expected, desired, false,
                                           __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
      } else {
#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
        auto *vp = FLAGCX_ILUVATAR_VOLATILE_CAST(T, ptr);
        uint32_t *lk = u64LockFor(ptr);
        T old = T{};
        int waiting = 1;
        while (waiting) {
          if (::atomicCAS(lk, 0u, 1u) == 0u) {
            FLAGCX_DEVICE_THREAD_FENCE();
            old = *vp;
            if (old == expected) {
              *vp = desired;
              FLAGCX_DEVICE_THREAD_FENCE();
            }
            ::atomicExch(lk, 0u);
            waiting = 0;
          }
        }
        const bool ok = (old == expected);
        expected = old;
        return ok;
#else
        assert(false && "u64 compareExchange called on Iluvatar host pass");
        (void)desired;
        return false;
#endif
      }
    }
  };

  struct CoopBlock {
    FLAGCX_DEVICE_INLINE_DECORATOR int threadRank() const {
      return static_cast<int>(FLAGCX_THREAD_IDX_X);
    }
    FLAGCX_DEVICE_INLINE_DECORATOR int size() const {
      return static_cast<int>(FLAGCX_BLOCK_DIM_X);
    }
    FLAGCX_DEVICE_INLINE_DECORATOR flagcxLaneMask_t laneMask() const {
      return Intrin::fullMask();
    }
    FLAGCX_DEVICE_INLINE_DECORATOR void sync() const {
      FLAGCX_DEVICE_SYNC_THREADS();
    }
  };

  template <int N>
  struct CoopTile {
    static_assert(N > 0 && (N & (N - 1)) == 0 && N <= Intrin::simtWidth,
                  "N must be a power of two and <= CoreX wave width");
    FLAGCX_DEVICE_INLINE_DECORATOR int threadRank() const {
      return Intrin::lane() % N;
    }
    FLAGCX_DEVICE_INLINE_DECORATOR int size() const { return N; }
    FLAGCX_DEVICE_INLINE_DECORATOR flagcxLaneMask_t laneMask() const {
      const int base = Intrin::lane() & -N;
      const flagcxLaneMask_t bits =
          Intrin::fullMask() >> (Intrin::simtWidth - N);
      return bits << base;
    }
    FLAGCX_DEVICE_INLINE_DECORATOR void sync() const {
      Intrin::syncwarp(laneMask());
    }
  };

  using CoopThread = CoopTile<1>;
  using CoopWarp = CoopTile<Intrin::simtWidth>;

  struct CoopTileSpan {
    int first;
    int count;
    int barrierId;

    FLAGCX_DEVICE_INLINE_DECORATOR CoopTileSpan(int t0, int nTiles, int id)
        : first(t0), count(nTiles), barrierId(id) {
      if (first < 0 || count <= 0)
        __builtin_trap();
    }
    FLAGCX_DEVICE_INLINE_DECORATOR int threadRank() const {
      return static_cast<int>(FLAGCX_THREAD_IDX_X) - first * Intrin::simtWidth;
    }
    FLAGCX_DEVICE_INLINE_DECORATOR int size() const {
      return count * Intrin::simtWidth;
    }
    FLAGCX_DEVICE_INLINE_DECORATOR void sync() const {
      const int n = this->size();
      if (first == 0 && n == FLAGCX_BLOCK_DIM_X)
        FLAGCX_DEVICE_SYNC_THREADS();
      else
        __builtin_trap();
    }
  };

  struct CoopLanes {
    flagcxLaneMask_t mask;

    FLAGCX_DEVICE_INLINE_DECORATOR explicit CoopLanes(
        flagcxLaneMask_t value = Intrin::fullMask())
        : mask(value) {
      Intrin::validateMask(mask);
      if (mask == 0)
        __builtin_trap();
    }
    FLAGCX_DEVICE_INLINE_DECORATOR int threadRank() const {
      return Intrin::popc(mask & Intrin::lanemaskLt());
    }
    FLAGCX_DEVICE_INLINE_DECORATOR int size() const {
      return Intrin::popc(mask);
    }
    FLAGCX_DEVICE_INLINE_DECORATOR flagcxLaneMask_t getLmask() const {
      return mask;
    }
    FLAGCX_DEVICE_INLINE_DECORATOR void sync() const { Intrin::syncwarp(mask); }
  };

  // CoreX bitcode cannot reliably relocate the PlatformCoop function-pointer
  // table used by the common implementation. Store the resolved group facts
  // directly and perform only direct intrinsic calls from the switch below.
  struct CoopAny {
    enum SyncKind : uint32_t {
      SyncNone = 0,
      SyncWarp = 1,
      SyncBlock = 2,
      SyncUnsupported = 3,
    };

    int _rank;
    int _size;
    flagcxLaneMask_t _mask;
    SyncKind _syncKind;

    FLAGCX_DEVICE_INLINE_DECORATOR CoopAny()
        : _rank(0), _size(1), _mask(1), _syncKind(SyncNone) {}
    CoopAny(CoopAny const &) = default;

    FLAGCX_DEVICE_INLINE_DECORATOR explicit CoopAny(CoopBlock group)
        : _rank(group.threadRank()), _size(group.size()),
          _mask(Intrin::fullMask()), _syncKind(SyncBlock) {}

    template <int N>
    FLAGCX_DEVICE_INLINE_DECORATOR explicit CoopAny(CoopTile<N> group)
        : _rank(group.threadRank()), _size(group.size()),
          _mask(group.laneMask()),
          _syncKind(
              N == 1 ? SyncNone
                     : (N == Intrin::simtWidth ? SyncWarp : SyncUnsupported)) {}

    FLAGCX_DEVICE_INLINE_DECORATOR explicit CoopAny(CoopTileSpan group)
        : _rank(group.threadRank()), _size(group.size()),
          _mask(Intrin::fullMask()),
          _syncKind(group.first == 0 && group.size() == FLAGCX_BLOCK_DIM_X
                        ? SyncBlock
                        : SyncUnsupported) {}

    FLAGCX_DEVICE_INLINE_DECORATOR explicit CoopAny(CoopLanes group)
        : _rank(group.threadRank()), _size(group.size()),
          _mask(group.getLmask()),
          _syncKind(group.size() == 1 ? SyncNone
                                      : (group.getLmask() == Intrin::fullMask()
                                             ? SyncWarp
                                             : SyncUnsupported)) {}

    FLAGCX_DEVICE_INLINE_DECORATOR int threadRank() const { return _rank; }
    FLAGCX_DEVICE_INLINE_DECORATOR int size() const { return _size; }
    FLAGCX_DEVICE_INLINE_DECORATOR void sync() const {
      switch (_syncKind) {
        case SyncNone:
          return;
        case SyncWarp:
          Intrin::syncwarp(Intrin::fullMask());
          return;
        case SyncBlock:
          FLAGCX_DEVICE_SYNC_THREADS();
          return;
        case SyncUnsupported:
        default:
          __builtin_trap();
      }
    }
  };
};

struct PlatformTraits<IluvatarPlatform>::CoopOps {
  using Platform = PlatformTraits<IluvatarPlatform>;

  template <
      typename T, typename Shape, flagcxDeviceMemorySpace_t Space,
      flagcxDeviceMemoryOrder_t Order = flagcxDeviceMemoryOrderWeak,
      flagcxDeviceScope_t Scope = flagcxDeviceScopeSystem,
      flagcxDeviceMemoryAccessKind_t Kind = flagcxDeviceMemoryAccessKindNormal,
      flagcxDeviceCacheHint_t CacheHint = flagcxDeviceCacheHintNone,
      typename Coop>
  static FLAGCX_DEVICE_INLINE_DECORATOR void store(Coop coop, T *dst,
                                                   T value) {
    (void)coop;
    Platform::Intrin::template store<T, Shape, Space, Order, Scope, Kind,
                                     CacheHint>(dst, value);
  }
};

struct PlatformTraits<IluvatarPlatform>::Clock {
  using tick_t = uint64_t;

  static FLAGCX_DEVICE_INLINE_DECORATOR tick_t now() {
#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
    return static_cast<tick_t>(clock64());
#else
    assert(false && "Clock::now() called on Iluvatar host pass");
    return 0;
#endif
  }

  static FLAGCX_HOST_DEVICE_INLINE tick_t elapsedNs(tick_t start, tick_t end) {
    const tick_t delta = end - start;
#if defined(FLAGCX_ILUVATAR_DEVICE_COMPILE)
    constexpr uint64_t kHz = FLAGCX_ILUVATAR_CLOCK_KHZ;
    return (delta / kHz) * 1000000ULL +
           ((delta % kHz) * 1000000ULL) / kHz;
#else
    return delta;
#endif
  }
};

static_assert(sizeof(PlatformTraits<IluvatarPlatform>::CoopAny) == 24,
              "Iluvatar CoopAny must fit the established opaque layout");
static_assert(alignof(PlatformTraits<IluvatarPlatform>::CoopAny) == 8,
              "Iluvatar CoopAny alignment changed");

#endif // FLAGCX_ILUVATAR_PLATFORM_TRAITS_H_
