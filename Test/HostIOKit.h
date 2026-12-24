// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Host substitutes for the kernel APIs used by NativeRamBlock's start, I/O and teardown.
#include <CommonCrypto/CommonDigest.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>
#include <mach/mach_time.h>

using SHA256_CTX = CC_SHA256_CTX;
#define SHA256_Init CC_SHA256_Init
#define SHA256_Update CC_SHA256_Update
#define SHA256_Final CC_SHA256_Final
using IOReturn = int;
using IOOptionBits = unsigned;
using UInt64 = uint64_t;
using UInt32 = uint32_t;
enum { kIOReturnSuccess, kIOReturnUnsupported, kIOReturnIOError, kIOReturnBadArgument, kIOReturnNotReady,
       kIOReturnNoMemory, kIOReturnNotWritable, kIODirectionIn, kIODirectionOut, THREAD_UNINT, kSecondScale };
struct IOStorageAttributes {};
struct IOStorageCompletion { void *target, *parameter; void (*action)(void *, void *, IOReturn, uint64_t); };
struct IOMemoryDescriptor {
  std::vector<uint8_t> &data;
  int direction;
  size_t limit = SIZE_MAX;
  std::function<void()> beforeCopy = {};
  int getDirection() const { return direction; }
  size_t getLength() const { return data.size(); }
  size_t readBytes(size_t pos, void *dst, size_t n) {
    if (beforeCopy) beforeCopy();
    assert(pos + n <= data.size());
    memcpy(dst, data.data() + pos, n);
    return n;
  }
  size_t writeBytes(size_t pos, const void *src, size_t n) {
    if (beforeCopy) beforeCopy();
    assert(pos + n <= data.size());
    n = pos < limit ? std::min(n, limit - pos) : 0;
    memcpy(data.data() + pos, src, n);
    return n;
  }
};

struct IOLock { std::mutex mutex; std::condition_variable cv; };
static IOLock *IOLockAlloc() { return new IOLock; }
static void IOLockFree(IOLock *l) { delete l; }
static void IOLockLock(IOLock *l) { l->mutex.lock(); }
static void IOLockUnlock(IOLock *l) { l->mutex.unlock(); }
static std::function<void()> onSleep;
static void IOLockSleep(IOLock *l, void *, int) {
  if (onSleep) onSleep();
  std::unique_lock<std::mutex> guard(l->mutex, std::adopt_lock);
  l->cv.wait(guard);
  guard.release();
}
static void IOLockWakeup(IOLock *l, void *, bool one) { if (one) l->cv.notify_one(); else l->cv.notify_all(); }
struct IORWLock { std::shared_mutex rw; };
static thread_local bool exclusive;
static IORWLock *IORWLockAlloc() { return new IORWLock; }
static void IORWLockFree(IORWLock *l) { delete l; }
static void IORWLockRead(IORWLock *l) { l->rw.lock_shared(); exclusive = false; }
static void IORWLockWrite(IORWLock *l) { l->rw.lock(); exclusive = true; }
static void IORWLockUnlock(IORWLock *l) { if (exclusive) l->rw.unlock(); else l->rw.unlock_shared(); }
using thread_call_param_t = void *;
using thread_call_t = void *;
static void *thread_call_allocate(void (*)(void *, void *), void *arg) { return arg; }
static void thread_call_cancel_wait(void *) {}
static void thread_call_free(void *) {}
static void thread_call_enter_delayed(void *, uint64_t) {}
static void clock_interval_to_deadline(unsigned, int, uint64_t *) {}

static size_t failSize, allocations, releases, published, logs;
static void *IOMallocZero(size_t n) { if (n == failSize) return nullptr; ++allocations; return calloc(1, n); }
static void IOFree(void *p, size_t) { ++releases; free(p); }
static void IOLog(const char *, ...) { ++logs; }
static std::map<std::string, uint32_t> boot;
static bool PE_parse_boot_argn(const char *key, void *p, size_t size) {
  auto it = boot.find(key);
  if (it == boot.end()) return false;
  assert(size == sizeof(it->second));
  memcpy(p, &it->second, size);
  return true;
}
extern "C" {
unsigned long gPhysBase = 4096, gPhysSize;
void IODTFreeLoaderInfo(const char *, void *, int) {}
}
static std::vector<uint8_t> packedSeed;
static bool packedInput = true;
static uintptr_t ml_static_ptovirt(uint64_t addr) {
  assert(addr == gPhysBase);
  return reinterpret_cast<uintptr_t>(packedSeed.data());
}
struct OSData {
  uint64_t range[2];
  unsigned getLength() const { return sizeof(range); }
  const void *getBytesNoCopy() const { return range; }
};
static const int gIODTPlane = 0;
struct IORegistryEntry {
  static IORegistryEntry *fromPath(const char *, int) { static IORegistryEntry e; return &e; }
  void release() {}
  OSData *getProperty(const char *key) {
    static OSData packed;
    packed = {{gPhysBase, gPhysSize}};
    return strcmp(key, packedInput ? "PackedRAMDisk" : "RAMDisk") == 0 ? &packed : nullptr;
  }
};
struct OSString {
  static OSString *withCString(const char *) { return new OSString; }
  void release() { delete this; }
};
struct OSNumber {
  static OSNumber *withNumber(uint64_t, unsigned) { return new OSNumber; }
  void release() { delete this; }
};
struct OSDictionary {
  static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
  bool setObject(const char *, OSString *) { return true; }
  void release() { delete this; }
};
struct IOService {
  void setProperty(const char *, void *) {}
  void registerService() { ++published; }
};
struct IOBlockStorageDevice : IOService {
  bool start(IOService *) { return true; }
  void stop(IOService *) {}
  void free() {}
};
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
#define OSDynamicCast(type, obj) static_cast<type *>(obj)
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
#define kIOMaximumBlockCountReadKey "br"
#define kIOMaximumBlockCountWriteKey "bw"
#define kIOMaximumByteCountReadKey "yr"
#define kIOMaximumByteCountWriteKey "yw"
#define kIOMaximumSegmentCountReadKey "sr"
#define kIOMaximumSegmentCountWriteKey "sw"
