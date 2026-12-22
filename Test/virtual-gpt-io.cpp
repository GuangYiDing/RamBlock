// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the driver's actual start, attach, request, flush and stop paths.
// Compile a second time with -DXNU_TARGET_OS_OSX=0 for the non-macOS control.
#include "HostIOKit.h"
#include <chrono>
#include <future>
#include <tuple>
#ifndef XNU_TARGET_OS_OSX
#define XNU_TARGET_OS_OSX 1
#endif
#define RAMBLOCK_HOST_TEST 1
#define override
#include "../NativeRamBlock.cpp"
#undef override

using Bytes = std::vector<uint8_t>;
using Image = std::map<uint64_t, Bytes>;
constexpr uint64_t pages = 33554432, sectors = pages * 8;
#if XNU_TARGET_OS_OSX
constexpr uint64_t start = 2048;
constexpr uint64_t end = start + sectors, blocks = end + 2048;
#endif
constexpr uint64_t firstData = 1025, window = firstData + pages;

// A sparse physical UFS window, independent of the driver's layout helpers.
// Record request boundaries, direction, FUA, readv grouping and actual bytes.
struct Window {
  Image durable, cache;
  std::vector<std::tuple<char, uint64_t, uint32_t, Bytes>> trace;
  std::vector<size_t> checks;  // number of completed store events at each GPT check
  unsigned failCheck = 0, failSync = 0;
  uint64_t failWrite = UINT64_MAX;
  void transfer(char op, uint64_t rel, uint32_t count, const uint8_t *src) {
    assert(count && rel < window && count <= window - rel);
    trace.emplace_back(op, rel, count, Bytes(src, src + count * 4096ULL));
  }
  int write(bool cached, uint64_t rel, uint32_t n, const void *src) {
    const auto *p = static_cast<const uint8_t *>(src);
    transfer(cached ? 'C' : 'W', rel, n, p);
    if (rel == failWrite) return 0;
    for (uint32_t i = 0; i < n; ++i, p += 4096)
      (cached ? cache : durable)[rel + i] = Bytes(p, p + 4096);
    return 1;
  }
} store;
static std::mutex storageLock;
static unsigned storeMode = 2;
extern "C" {
bool ml_static_mfree_prepare(vm_offset_t, vm_size_t) { return false; }
unsigned native_ufs_store_mode() { return storeMode; }
unsigned native_ufs_store_gpt_check() {
  store.checks.push_back(store.trace.size());
  return store.checks.size() != store.failCheck;
}
int native_ufs_store_open(uint64_t n, uint64_t *base, const char **) {
  assert(n == window);
  *base = 123456;
  store.trace.emplace_back('O', 0, n, Bytes{});
  return 1;
}
int native_ufs_store_read(uint64_t rel, uint32_t n, void *dst) {
  std::lock_guard<std::mutex> lock(storageLock);
  auto *p = static_cast<uint8_t *>(dst);
  for (uint32_t i = 0; i < n; ++i) {
    const auto &data = store.cache.count(rel + i) ? store.cache : store.durable;
    if (data.count(rel + i)) memcpy(p + i * 4096, data.at(rel + i).data(), 4096);
    else memset(p + i * 4096, 0xa5, 4096);
  }
  store.transfer('R', rel, n, p);
  return 1;
}
int native_ufs_store_readv(const NativeUfsStoreRun *runs, uint32_t n) {
  {
    std::lock_guard<std::mutex> lock(storageLock);
    store.trace.emplace_back('V', runs[0].rel, n, Bytes{});
  }
  for (uint32_t i = 0; i < n; ++i)
    if (!native_ufs_store_read(runs[i].rel, runs[i].blocks, runs[i].dst)) return 0;
  return 1;
}
int native_ufs_store_write(uint64_t rel, uint32_t n, const void *src) {
  std::lock_guard<std::mutex> lock(storageLock);
  return store.write(false, rel, n, src);
}
int native_ufs_store_write_cached(uint64_t rel, uint32_t n, const void *src) {
  std::lock_guard<std::mutex> lock(storageLock);
  return store.write(true, rel, n, src);
}
int native_ufs_store_sync() {
  std::lock_guard<std::mutex> lock(storageLock);
  store.trace.emplace_back('S', 0, 0, Bytes{});
  if (store.failSync && !--store.failSync) return 0;
  for (auto &item : store.cache) store.durable[item.first] = std::move(item.second);
  store.cache.clear();
  return 1;
}
}

// Three distinct nonzero pages at 0, 1 and the last page of a 128 GiB disk.
static void seed(uint64_t n = pages) {
  packedSeed.assign(64 + 3 * 4096, 0);
  auto put = [](size_t at, uint64_t v) { memcpy(packedSeed.data() + at, &v, 8); };
  memcpy(packedSeed.data(), "DBRDISK1", 8);
  put(8, 1 + (4096ULL << 32));
  put(16, n * 4096);
  put(24, 2);
  put(40, 8192);
  put(48, (n - 1) * 4096);
  put(56, 4096);
  for (size_t i = 64; i < packedSeed.size(); ++i) packedSeed[i] = i % 251;
  memcpy(packedSeed.data() + 96, "NXSB", 4);
  put(100, 4096);
  put(104, n);
  gPhysSize = packedSeed.size();
}

struct Completion {
  unsigned calls = 0;
  IOReturn status = -1;
  uint64_t actual = 0;
  static void done(void *ctx, void *, IOReturn s, uint64_t n) {
    auto &self = *static_cast<Completion *>(ctx);
    ++self.calls;
    self.status = s;
    self.actual = n;
  }
};

static void request(NativeRamBlock &disk, int direction, uint64_t lba, uint64_t n, Bytes &data,
                    IOReturn startStatus = 0, IOReturn status = 0, size_t limit = SIZE_MAX,
                    std::function<void()> hook = {}) {
  IOMemoryDescriptor desc{data, direction, limit, hook};
  Completion cb;
  IOStorageCompletion completion{&cb, nullptr, Completion::done};
  assert(disk.doAsyncReadWrite(&desc, lba, n, nullptr, &completion) == startStatus);
  if (startStatus) assert(cb.calls == 0);
  else {
    assert(cb.calls == 1 && cb.status == status);
    assert(cb.actual == (status ? (limit == SIZE_MAX ? 0 : limit) : n * 512));
  }
}
static Bytes readDisk(NativeRamBlock &disk, uint64_t lba, uint64_t n) {
  Bytes data(n * 512, 0x99);
  request(disk, kIODirectionIn, lba, n, data);
  return data;
}
static void writeDisk(NativeRamBlock &disk, uint64_t lba, Bytes data, IOReturn status = 0) {
  request(disk, kIODirectionOut, lba, data.size() / 512, data, 0, status);
}
static void startDisk(NativeRamBlock &disk, uint64_t expected) {
  size_t before = published;
  assert(disk.start(nullptr) && published == before + 1);
  uint64_t last, sector;
  bool ro = true;
  assert(!disk.reportMaxValidBlock(&last) && last == expected - 1);
  assert(!disk.reportBlockSize(&sector) && sector == 512 && !disk.reportWriteProtection(&ro) && !ro);
}
static void finish(NativeRamBlock &disk) {
  disk.stop(nullptr);
  disk.free();
  assert(allocations == releases);
}

static void controls() {
  for (uint64_t n : {8ULL, 33554432ULL}) {
    seed(n);
    if (XNU_TARGET_OS_OSX && n == pages) boot["ramblock-gpt"] = 0;
    NativeRamBlock disk;
    startDisk(disk, n * 8);
    assert(readDisk(disk, 0, 16) == Bytes(packedSeed.begin() + 64, packedSeed.begin() + 64 + 8192));
    assert(readDisk(disk, n * 8 - 8, 8) == Bytes(packedSeed.end() - 4096, packedSeed.end()));
    assert(readDisk(disk, 16, 8) == Bytes(4096));
    if (n == 8) {
      writeDisk(disk, 3, Bytes(512, 0x74));
      assert(readDisk(disk, 3, 1) == Bytes(512, 0x74));
    }
    finish(disk);
    boot.clear();
  }
  seed();
  packedSeed[96] = 'Z';  // packed, but not an APFS seed
  NativeRamBlock other;
  startDisk(other, sectors);
  assert(readDisk(other, 0, 1)[32] == 'Z');
  finish(other);
  packedInput = false;
  packedSeed.assign(8192, 0x23);
  gPhysSize = packedSeed.size();
  NativeRamBlock dense;
  startDisk(dense, 16);
  assert(readDisk(dense, 0, 16) == packedSeed);
  finish(dense);
  packedInput = true;
  puts("PASS CFG-01: raw fallback, small, non-APFS and dense media");
}

#if XNU_TARGET_OS_OSX
static Bytes identity(NativeRamBlock &disk) {
  uint64_t base, size;
  Bytes hash(32);
  assert(disk.seedInfo(&base, &size, hash.data()) && base == 0 && size == sectors * 512);
  assert(native_ram_block_bytes == size && !memcmp(hash.data(), native_ram_block_seed_sha256, 32));
  return hash;
}

static void boundaries(NativeRamBlock &disk, bool early) {
  const size_t count = store.trace.size(), alloc = allocations, log = logs;
  auto head = readDisk(disk, 0, 34);
  assert(head[450] == 0xee && head[510] == 0x55 && head[511] == 0xaa);
  assert(!memcmp(head.data() + 512, "EFI PART", 8) && memcmp(head.data() + 32, "NXSB", 4));
  auto tail = readDisk(disk, blocks - 33, 33);
  assert(!memcmp(tail.data(), head.data() + 1024, 16384) && !memcmp(tail.data() + 16384, "EFI PART", 8));
  assert(readDisk(disk, 34, 2014) == Bytes(2014 * 512));
  assert(readDisk(disk, end, 2015) == Bytes(2015 * 512));
  Bytes buf(1024);
  for (uint64_t lba : {uint64_t(0), uint64_t(1), uint64_t(2), start - 1, end, blocks - 33, blocks - 2, blocks - 1})
    request(disk, kIODirectionOut, lba, 1, buf, kIOReturnNotWritable);
  for (uint64_t lba : {start - 1, end - 1})
    request(disk, kIODirectionOut, lba, 2, buf, kIOReturnNotWritable);
  assert(logs == log + (early ? 1 : 0));
  if (early) request(disk, kIODirectionOut, start, 1, buf, kIOReturnNotReady);
  for (int dir : {kIODirectionOut, kIODirectionIn}) {
    request(disk, dir, start, 0, buf, kIOReturnBadArgument);
    request(disk, dir, blocks, 1, buf, kIOReturnBadArgument);
    request(disk, dir, blocks - 1, 2, buf, kIOReturnBadArgument);
    request(disk, dir, UINT64_MAX, 2, buf, kIOReturnBadArgument);
    request(disk, dir, 1, UINT64_MAX, buf, kIOReturnBadArgument);
    request(disk, dir, 1, 3, buf, kIOReturnBadArgument);
  }
  assert(store.trace.size() == count);
  Bytes first = early ? Bytes(packedSeed.begin() + 64, packedSeed.begin() + 576) : Bytes(512, 0x77);
  Bytes last = early ? Bytes(packedSeed.end() - 512, packedSeed.end()) : Bytes(512, 0x88);
  assert(readDisk(disk, start, 1) == first);
  assert(readDisk(disk, start + 8, 1) == Bytes(packedSeed.begin() + 4160, packedSeed.begin() + 4672));
  assert(readDisk(disk, end - 1, 1) == last);
  first.insert(first.begin(), 512, 0);
  last.resize(1024);
  assert(readDisk(disk, start - 1, 2) == first && readDisk(disk, end - 1, 2) == last);
  for (size_t limit : {17, 512, 635})
    request(disk, kIODirectionIn, start - 1, 2, buf, 0, kIOReturnIOError, limit);
  assert(allocations == alloc);
}

static void discovery() {
  seed();
  failSize = 17920;
  const size_t registrations = published;
  NativeRamBlock bad;
  assert(!bad.start(nullptr) && published == registrations);
  bad.free();
  assert(allocations == releases);
  failSize = 0;
  puts("PASS CFG-02: metadata allocation failure before registration");
  NativeRamBlock disk;
  startDisk(disk, blocks);
  const Bytes hash = identity(disk);
  boundaries(disk, true);
  boot["data-reset"] = 1;
  disk.attachStore();
  assert(native_data_persist_state == 3 && native_data_persist_pages == pages);
  writeDisk(disk, start, Bytes(512, 0x77));
  writeDisk(disk, end - 1, Bytes(512, 0x88));
  boundaries(disk, false);
  assert(identity(disk) == hash);
  finish(disk);
  boot.clear();
  puts("PASS GPT-01, MAP-01..06, WRITE-01..03: early and direct, short copies, single completion");
}

// Expected pages and bits are derived from the original request addresses,
// never from an address returned by the driver or by persist::pageBlock.
static Image replay(bool wrapped, bool cached) {
  store = {};
  if (!wrapped) boot["ramblock-gpt"] = 0;
  if (!cached) boot["data-fua"] = 1;
  boot["data-reset"] = 1;
  const uint64_t base = wrapped ? start : 0;
  NativeRamBlock disk;
  startDisk(disk, wrapped ? blocks : sectors);
  const auto hash = identity(disk);
  disk.attachStore();
  assert(native_data_persist_state == 3);
  assert(store.checks == (wrapped ? std::vector<size_t>{0, 1, 6} : std::vector<size_t>{0, 6}));
  assert(native_data_persist_gpt == 1 && native_data_persist_gpt_window == (wrapped ? 1 : 0xff));
  assert(native_data_persist_gpt_after == 1);
  const auto &header = store.durable.at(0);
  assert(!memcmp(header.data(), "SHNGDATA", 8) && !memcmp(header.data() + 24, hash.data(), 32));
  uint64_t diskPages;
  memcpy(&diskPages, header.data() + 16, 8);
  assert(diskPages == pages);
  bool back;
  assert(!disk.getWriteCacheState(&back) && back == cached);
  Image expected;
  const size_t initial = store.trace.size();
  for (uint64_t page : {uint64_t(0), uint64_t(32767), uint64_t(32768), pages - 1}) {
    Bytes value(4096);
    if (!page) std::copy_n(packedSeed.begin() + 64, 4096, value.begin());
    if (page == pages - 1) std::copy_n(packedSeed.end() - 4096, 4096, value.begin());
    const unsigned slice = page == pages - 1 ? 7 : 3;
    Bytes change(512, uint8_t(page % 251 + 1));
    std::copy(change.begin(), change.end(), value.begin() + slice * 512);
    writeDisk(disk, base + page * 8 + slice, change);
    assert(readDisk(disk, base + page * 8, 8) == value);
    expected[page] = value;
  }
  const auto &first = store.trace.at(initial);
  assert(std::get<0>(first) == (cached ? 'C' : 'W') && std::get<1>(first) == 1025);
  if (cached) {
    assert(!store.durable.count(1025) && !store.durable.at(1)[0]);
    size_t before = store.trace.size();
    assert(!disk.doSynchronizeCache());
    assert(store.trace.size() == before + 5);
    for (unsigned i = 0; i < 5; ++i) {
      const auto &event = store.trace[before + i];
      assert(std::get<0>(event) == "SCCCS"[i]);
      constexpr unsigned order[] = {0, 1, 2, 1024, 0};
      assert(std::get<1>(event) == order[i]);
    }
  } else {
    assert(std::get<0>(store.trace[initial + 1]) == 'W' && std::get<1>(store.trace[initial + 1]) == 1);
    assert(store.durable.at(1025) == expected.at(0) && store.durable.at(1)[0] == 1);
  }
  constexpr uint64_t run = 65536;
  Bytes large(4 << 20);
  for (size_t i = 0; i < large.size(); ++i) large[i] = (i / 4096 + i) % 251;
  for (unsigned i = 0; i < 1024; ++i)
    expected[run + i] = Bytes(large.begin() + i * 4096, large.begin() + (i + 1) * 4096);
  writeDisk(disk, base + run * 8, large);
  size_t pos = store.trace.size();
  assert(readDisk(disk, base + run * 8, 8192) == large);
  for (unsigned i = 0; i < 4; ++i) {
    auto &v = store.trace.at(pos++);
    assert(std::get<0>(v) == 'V' && std::get<2>(v) == 4);
    for (unsigned j = 0; j < 4; ++j) {
      auto &r = store.trace.at(pos++);
      assert(std::get<0>(r) == 'R' && std::get<1>(r) == firstData + run + 256 * i + j * 64 && std::get<2>(r) == 64);
    }
  }
  assert(pos == store.trace.size() && !disk.doSynchronizeCache());
  pos = store.trace.size();
  assert(!disk.doSynchronizeCache() && store.trace.size() == pos && store.cache.empty());
  Bytes bits(1024 * 4096);
  for (auto &item : expected) {
    assert(store.durable.at(firstData + item.first) == item.second);
    bits[item.first / 8] |= 1 << (item.first % 8);
  }
  assert(store.durable.size() == firstData + expected.size());
  for (unsigned i = 0; i < 1024; ++i)
    assert(!memcmp(store.durable.at(1 + i).data(), bits.data() + 4096 * i, 4096));
  assert(identity(disk) == hash);
  finish(disk);
  boot.clear();
  return expected;
}

static void roundTrip(bool cached) {
  Image expected = replay(false, cached);
  Window stable = std::move(store);
  assert(replay(true, cached) == expected);
  assert(stable.trace == store.trace && stable.durable == store.durable);
  printf("PASS DATA-03..04, WRITE-04, FLUSH-01: %s, %zu identical events, %zu identical physical blocks\n",
         cached ? "write-back" : "write-through", stable.trace.size(), stable.durable.size());

  // Reboot from just the durable stable image. Overwrite one sector of a
  // present page via the GPT device and reopen its result in the raw view.
  store = {};
  store.durable = std::move(stable.durable);
  for (bool wrapped : {true, false}) {
    if (!wrapped) boot["ramblock-gpt"] = 0;
    const uint64_t base = wrapped ? start : 0;
    NativeRamBlock disk;
    startDisk(disk, wrapped ? blocks : sectors);
    disk.attachStore();
    assert(native_data_persist_state == 2 && native_data_persist_header == 0);
    assert(native_data_persist_present == expected.size());
    for (const auto &item : expected) assert(readDisk(disk, base + item.first * 8, 8) == item.second);
    if (wrapped) {
      const auto old = store.durable;
      writeDisk(disk, start + 32768 * 8 + 1, Bytes(512, 0xfe));
      std::fill_n(expected[32768].begin() + 512, 512, 0xfe);
      assert(!disk.doSynchronizeCache());
      assert(store.durable.at(1025 + 32768) == expected[32768]);
      for (const auto &item : old)
        if (item.first != 1025 + 32768) assert(store.durable.at(item.first) == item.second);
    }
    finish(disk);
    boot.clear();
  }
  puts("PASS DATA-01..02: stable -> next -> stable, both resumed, all 1028 pages match");
}

static void refusals() {
  for (unsigned i = 0; i < 4; ++i) {
    store.checks.clear();
    store.trace.clear();
    if (i == 0) packedSeed.back() ^= 1;  // change the seed digest while preserving the superblock
    if (i == 1) store.durable.at(0)[60] ^= 1;  // corrupt the header CRC
    if (i >= 2) {
      store.failCheck = i - 1;  // before / after opening the physical window
      boot["data-reset"] = 1;
    }
    const auto before = store.durable;
    NativeRamBlock disk;
    startDisk(disk, blocks);
    disk.attachStore();
    assert(native_data_persist_state == (i < 2 ? 7 : 4));
    if (i < 2) assert(native_data_persist_header == (i == 0 ? 3 : 2));
    else {
      assert(store.checks.size() == i - 1 && store.trace.size() == i - 2);
      assert(native_data_persist_gpt == (i == 2 ? 0 : 1));
      assert(native_data_persist_gpt_window == (i == 2 ? 0xff : 0));
      assert(native_data_persist_gpt_after == 0xff);
    }
    Bytes buf(512);
    request(disk, kIODirectionOut, start, 1, buf, kIOReturnNotReady);
    finish(disk);
    assert(before == store.durable && store.cache.empty());
    for (auto &event : store.trace) assert(std::get<0>(event) == 'O' || std::get<0>(event) == 'R');
    if (i == 0) packedSeed.back() ^= 1;
    if (i == 1) store.durable.at(0)[60] ^= 1;
    boot.clear();
  }
  // A read-only probe cannot restore a large overlay through the small
  // disk's page table. Refuse the unsupported restore without touching it.
  storeMode = 1;
  store.failCheck = 0;
  store.trace.clear();
  NativeRamBlock probe;
  startDisk(probe, blocks);
  probe.attachStore();
  assert(native_data_persist_state == 4);
  Bytes buf(512);
  request(probe, kIODirectionOut, start, 1, buf, kIOReturnNotReady);
  finish(probe);
  for (auto &event : store.trace) assert(std::get<0>(event) == 'O' || std::get<0>(event) == 'R');
  storeMode = 2;
  puts("PASS DATA-05..06: wrong seed, bad header and both physical GPT failures cause no writes");
}

static void resetDiagnostics() {
  store = {};
  store.failCheck = 3;
  boot["data-reset"] = 1;
  NativeRamBlock disk;
  startDisk(disk, blocks);
  disk.attachStore();
  // Open, read header, write and sync bitmap, write and sync header.
  assert(store.trace.size() == 6);
  for (size_t i = 0; i < store.trace.size(); ++i) assert(std::get<0>(store.trace[i]) == "ORWSWS"[i]);
  assert(std::get<1>(store.trace[2]) == 1 && std::get<1>(store.trace[4]) == 0);
  assert((store.checks == std::vector<size_t>{0, 1, store.trace.size()}));
  assert(native_data_persist_gpt == 1 && native_data_persist_gpt_window == 1);
  assert(native_data_persist_gpt_after == 0 && native_data_persist_state == 3);
  finish(disk);
  boot.clear();
  puts("PASS DATA-07: post-reset GPT result recorded separately after both syncs");
}

static void faults() {
  for (unsigned i = 0; i < 6; ++i) {
    store = {};
    boot["data-reset"] = 1;
    if (i < 2) boot["data-fua"] = 1;
    NativeRamBlock disk;
    startDisk(disk, blocks);
    disk.attachStore();
    if (i < 4) store.failWrite = i % 2 ? 1 : 1025;
    else store.failSync = i - 3;
    writeDisk(disk, start, Bytes(4096, 0xe3), i < 3 ? kIOReturnIOError : 0);
    if (i >= 2) assert(disk.doSynchronizeCache() == kIOReturnIOError);
    assert(native_data_persist_state == 5);
    const auto count = store.trace.size();
    writeDisk(disk, start + 8, Bytes(4096, 0x33), kIOReturnIOError);
    finish(disk);
    assert(store.trace.size() == count && store.durable.at(1)[0] == 0);
    boot.clear();
  }
  // Queue a second request behind the failing writer's range lock. It
  // passed the initial error check but must never reach the medium.
  store = {};
  boot["data-reset"] = 1;
  NativeRamBlock disk;
  startDisk(disk, blocks);
  disk.attachStore();
  store.failWrite = 1025;
  const size_t before = store.trace.size();
  std::promise<void> locked, waiting;
  auto blocked = waiting.get_future();
  std::once_flag once;
  onSleep = [&] { std::call_once(once, [&] { waiting.set_value(); }); };
  std::thread writer([&] {
    Bytes data(4096, 0xab);
    request(disk, kIODirectionOut, start, 8, data, 0, kIOReturnIOError, SIZE_MAX, [&] {
      locked.set_value();
      assert(blocked.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    });
  });
  locked.get_future().wait();
  writeDisk(disk, start, Bytes(4096, 0xba), kIOReturnIOError);
  writer.join();
  onSleep = {};
  assert(store.trace.size() == before + 1);
  finish(disk);
  boot.clear();
  puts("PASS FLUSH-02: FUA and cached page/bitmap faults, both sync faults, later writes blocked");
}
// Pin a mixed read and two disjoint writes at their descriptor copies.
// stop() must sleep on inflight before any of these requests can finish.
static void lifecycle() {
  store = {};
  boot["data-reset"] = 1;
  NativeRamBlock disk;
  startDisk(disk, blocks);
  disk.attachStore();
  const size_t before = releases;
  std::mutex mutex;
  std::condition_variable cv;
  unsigned copying = 0;
  bool sleeping = false, resume = false;
  auto pause = [&] {
    std::unique_lock<std::mutex> lock(mutex);
    if (!resume) {
      ++copying;
      cv.notify_all();
      cv.wait(lock, [&] { return resume; });
    }
  };
  auto waitFor = [&](auto ready) {
    std::unique_lock<std::mutex> lock(mutex);
    assert(cv.wait_for(lock, std::chrono::seconds(10), ready));
  };
  onSleep = [&] {
    std::lock_guard<std::mutex> lock(mutex);
    sleeping = true;
    cv.notify_all();
  };
  auto write = [&](unsigned index) {
    Bytes data(4096, index);
    request(disk, kIODirectionOut, start + index * 8, 8, data, 0, 0, SIZE_MAX, pause);
  };
  std::thread writer1(write, 2), writer2(write, 3);
  std::thread reader([&] {
    Bytes data(1024, 0xaa);
    request(disk, kIODirectionIn, start - 1, 2, data, 0, 0, SIZE_MAX, pause);
    assert(!memcmp(data.data() + 544, "NXSB", 4));
  });
  waitFor([&] { return copying == 3; });
  std::thread stopper([&] { disk.stop(nullptr); });
  waitFor([&] { return sleeping; });
  assert(releases == before);
  Bytes data(512);
  request(disk, kIODirectionIn, 0, 1, data, kIOReturnNotReady);
  {
    std::lock_guard<std::mutex> lock(mutex);
    resume = true;
    cv.notify_all();
  }
  writer1.join();
  writer2.join();
  reader.join();
  stopper.join();
  onSleep = {};
  assert(releases == before + 1 && store.cache.empty());
  for (unsigned i : {2, 3}) assert(store.durable.at(1025 + i) == Bytes(4096, i));
  disk.free();
  assert(releases == allocations);
  boot.clear();
  puts("PASS LIFE-01: stop waits for mixed read and concurrent writes, flushes, frees once");
}
#endif

int main() {
  controls();
#if XNU_TARGET_OS_OSX
  discovery();
  roundTrip(false);
  roundTrip(true);
  refusals();
  resetDiagnostics();
  faults();
  lifecycle();
#endif
}
