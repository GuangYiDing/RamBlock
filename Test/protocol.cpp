// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the pre-registration properties with the macOS SDK keys and retaining IOKit stand-ins.
#include <cassert>
#include <cstdio>
#include <map>
#include <string>

static int live, step, failAt;
static bool fail() { return ++step == failAt; }

struct Object {
  int refs = 1;
  Object() { ++live; }
  virtual ~Object() { --live; }
  void release() { if (!--refs) delete this; }
};
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)

struct OSString : Object {
  std::string value;
  explicit OSString(const char *s) : value(s) {}
  static OSString *withCString(const char *s) { return fail() ? nullptr : new OSString(s); }
};

struct OSDictionary : Object {
  std::map<std::string, OSString *> entries;
  static OSDictionary *withCapacity(unsigned) { return fail() ? nullptr : new OSDictionary; }
  bool setObject(const char *key, OSString *s) {
    if (fail()) return false;
    ++s->refs;
    entries.emplace(key, s);
    return true;
  }
  ~OSDictionary() override { for (auto &item : entries) item.second->release(); }
};

struct IOService {
  OSDictionary *protocol = nullptr;
  bool setProperty(const char *key, OSDictionary *d) {
    assert(!protocol && std::string(key) == "Protocol Characteristics");
    if (fail()) return false;
    ++d->refs;
    protocol = d;
    return true;
  }
  ~IOService() { OSSafeReleaseNULL(protocol); }
};

#include "../StorageProtocol.h"

static void check(bool large, int fault) {
  step = 0;
  failAt = fault;
  IOService device;
  ramBlockPublishProtocol(&device, large);
  assert(bool(device.protocol) == (large && !fault));
  if (device.protocol) {
    auto &entries = device.protocol->entries;
    assert(entries.size() == 2);
    assert(entries.at("Physical Interconnect")->value == "UFS");
    assert(entries.at("Physical Interconnect Location")->value == "Internal");
  }
}

int main() {
  check(false, 0);
  assert(!step && !live);
  check(true, 0);
  assert(!live);
  const int steps = step;
  for (int i = 1; i <= steps; ++i) {
    check(true, i);
    assert(!live);
  }
  puts("PASS: Data protocol, volatile disk, allocation and publication failures, release balance");
}
