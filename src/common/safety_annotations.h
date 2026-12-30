#pragma once

#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <utility>

// Compiler capability, lifetime, and initialization annotations.
// Zero runtime overhead; non-Clang toolchains compile annotations to no-ops.

#if defined(__clang__)
#define CACHE_THREAD_ANNOTATION_ATTRIBUTE(x) __attribute__((x))
#else
#define CACHE_THREAD_ANNOTATION_ATTRIBUTE(x)
#endif

#define CACHE_CAPABILITY(x) CACHE_THREAD_ANNOTATION_ATTRIBUTE(capability(x))
#define CACHE_SCOPED_CAPABILITY CACHE_THREAD_ANNOTATION_ATTRIBUTE(scoped_lockable)
#define CACHE_GUARDED_BY(x) CACHE_THREAD_ANNOTATION_ATTRIBUTE(guarded_by(x))
#define CACHE_ACQUIRED_BEFORE(...) CACHE_THREAD_ANNOTATION_ATTRIBUTE(acquired_before(__VA_ARGS__))
#define CACHE_REQUIRES(...) CACHE_THREAD_ANNOTATION_ATTRIBUTE(requires_capability(__VA_ARGS__))
#define CACHE_ACQUIRE(...) CACHE_THREAD_ANNOTATION_ATTRIBUTE(acquire_capability(__VA_ARGS__))
#define CACHE_ACQUIRE_SHARED(...) \
  CACHE_THREAD_ANNOTATION_ATTRIBUTE(acquire_shared_capability(__VA_ARGS__))
#define CACHE_RELEASE(...) CACHE_THREAD_ANNOTATION_ATTRIBUTE(release_capability(__VA_ARGS__))
#define CACHE_RELEASE_SHARED(...) \
  CACHE_THREAD_ANNOTATION_ATTRIBUTE(release_shared_capability(__VA_ARGS__))
#define CACHE_TRY_ACQUIRE(...) \
  CACHE_THREAD_ANNOTATION_ATTRIBUTE(try_acquire_capability(__VA_ARGS__))
#define CACHE_EXCLUDES(...) CACHE_THREAD_ANNOTATION_ATTRIBUTE(locks_excluded(__VA_ARGS__))
#define CACHE_NO_THREAD_SAFETY_ANALYSIS CACHE_THREAD_ANNOTATION_ATTRIBUTE(no_thread_safety_analysis)

#if defined(__clang__) && defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::lifetimebound)
#define CACHE_LIFETIMEBOUND [[clang::lifetimebound]]
#else
#define CACHE_LIFETIMEBOUND
#endif
#if __has_cpp_attribute(clang::uninitialized)
#define CACHE_UNINITIALIZED [[clang::uninitialized]]
#else
#define CACHE_UNINITIALIZED
#endif
#else
#define CACHE_LIFETIMEBOUND
#define CACHE_UNINITIALIZED
#endif

namespace common {

class CACHE_CAPABILITY("mutex") Mutex {
 public:
  Mutex() = default;
  Mutex(const Mutex&) = delete;
  Mutex& operator=(const Mutex&) = delete;

  void lock() CACHE_ACQUIRE() { mu_.lock(); }
  bool try_lock() CACHE_TRY_ACQUIRE(true) { return mu_.try_lock(); }
  void unlock() CACHE_RELEASE() { mu_.unlock(); }

  std::mutex& native() noexcept { return mu_; }

 private:
  std::mutex mu_;
};

class CACHE_SCOPED_CAPABILITY MutexLock {
 public:
  explicit MutexLock(Mutex& mu) CACHE_ACQUIRE(mu) : mu_(mu) { mu_.lock(); }
  ~MutexLock() CACHE_RELEASE() { mu_.unlock(); }

  MutexLock(const MutexLock&) = delete;
  MutexLock& operator=(const MutexLock&) = delete;

 private:
  Mutex& mu_;
};

class CACHE_SCOPED_CAPABILITY UniqueMutexLock {
 public:
  explicit UniqueMutexLock(Mutex& mu) CACHE_ACQUIRE(mu) : lock_(mu.native()) {}
  ~UniqueMutexLock() CACHE_RELEASE() = default;

  UniqueMutexLock(const UniqueMutexLock&) = delete;
  UniqueMutexLock& operator=(const UniqueMutexLock&) = delete;

  template <typename Predicate>
  void wait(std::condition_variable& cv, Predicate&& pred) {
    cv.wait(lock_, std::forward<Predicate>(pred));
  }

 private:
  std::unique_lock<std::mutex> lock_;
};

class CACHE_CAPABILITY("mutex") SharedMutex {
 public:
  SharedMutex() = default;
  SharedMutex(const SharedMutex&) = delete;
  SharedMutex& operator=(const SharedMutex&) = delete;

  void lock() CACHE_ACQUIRE() { mu_.lock(); }
  void unlock() CACHE_RELEASE() { mu_.unlock(); }
  void lock_shared() CACHE_ACQUIRE_SHARED() { mu_.lock_shared(); }
  void unlock_shared() CACHE_RELEASE_SHARED() { mu_.unlock_shared(); }

 private:
  std::shared_mutex mu_;
};

class CACHE_SCOPED_CAPABILITY SharedMutexWriteLock {
 public:
  explicit SharedMutexWriteLock(SharedMutex& mu) CACHE_ACQUIRE(mu) : mu_(mu) { mu_.lock(); }
  ~SharedMutexWriteLock() CACHE_RELEASE() { mu_.unlock(); }

  SharedMutexWriteLock(const SharedMutexWriteLock&) = delete;
  SharedMutexWriteLock& operator=(const SharedMutexWriteLock&) = delete;

 private:
  SharedMutex& mu_;
};

class CACHE_SCOPED_CAPABILITY SharedMutexReadLock {
 public:
  explicit SharedMutexReadLock(SharedMutex& mu) CACHE_ACQUIRE_SHARED(mu) : mu_(mu) {
    mu_.lock_shared();
  }
  // Clang models SCOPED_CAPABILITY destructors as releasing the scoped object
  // generically (exclusive on `this`), automatically matching the shared
  // acquisition of `mu_` in the constructor.
  ~SharedMutexReadLock() CACHE_RELEASE() { mu_.unlock_shared(); }

  SharedMutexReadLock(const SharedMutexReadLock&) = delete;
  SharedMutexReadLock& operator=(const SharedMutexReadLock&) = delete;

 private:
  SharedMutex& mu_;
};

}  // namespace common
