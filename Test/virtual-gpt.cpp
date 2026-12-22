// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fixed vectors generated independently with Python hashlib, uuid.bytes_le,
// struct.pack and zlib.crc32 from the 128 GiB seed identity (not the DBR hash).
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <memory>
#include <vector>
#include "../VirtualGPT.h"

static constexpr uint8_t seed[] = {
  0x05,0x54,0xc5,0x82,0xe4,0x27,0xb8,0x27,0x6d,0xe8,0xb4,0xe5,0xf2,0x9e,0x6e,0x67,
  0x81,0xd1,0x5e,0xf7,0xf1,0x3b,0x83,0x61,0x1a,0x94,0x2a,0x30,0xab,0x89,0x0c,0xe9
};
static void sha256(const uint8_t *p, size_t n, uint8_t *digest) {
  CC_SHA256(p, static_cast<CC_LONG>(n), digest);
}

// Independent reader: no driver LE, layout, or CRC helpers.
static uint64_t le(const uint8_t *p, unsigned bytes = 8) {
  uint64_t v = 0;
  for (unsigned i = 0; i < bytes; ++i) v |= uint64_t(p[i]) << (8 * i);
  return v;
}

static uint32_t crc(const uint8_t *p, size_t n) {
  uint32_t table[256];
  for (unsigned i = 0; i < 256; ++i) {
    uint32_t v = i;
    for (int j = 0; j < 8; ++j) v = (v & 1) ? 0xedb88320u ^ (v >> 1) : v >> 1;
    table[i] = v;
  }
  uint32_t v = UINT32_MAX;
  while (n--) v = table[(v ^ *p++) & 255] ^ (v >> 8);
  return ~v;
}

static bool valid(const uint8_t *h, const uint8_t *entries) {
  if (memcmp(h, "EFI PART", 8) || le(h + 12, 4) != 92 || le(h + 80, 4) != 128 || le(h + 84, 4) != 128) return false;
  uint8_t copy[92];
  memcpy(copy, h, sizeof(copy));
  memset(copy + 16, 0, 4);
  return crc(copy, sizeof(copy)) == le(h + 16, 4) && crc(entries, 16384) == le(h + 88, 4);
}

static bool zeros(const uint8_t *p, size_t n) {
  return std::all_of(p, p + n, [](uint8_t v) { return !v; });
}

int main() {
  gpt::VirtualGPTLayout layout;
  auto meta = std::make_unique<gpt::VirtualGPTMetadata>();
  assert(!gpt::makeLayout(0, layout) && !gpt::makeLayout(7, layout));
  assert(!gpt::makeLayout(UINT64_MAX - 7, layout) && !gpt::makeLayout((UINT64_MAX / 512) & ~7ULL, layout));
  assert(gpt::makeLayout(1ULL << 32, layout) && gpt::buildMetadata(layout, seed, *meta, sha256));
  assert(le(meta->pmbr + 458, 4) == UINT32_MAX);
  assert(gpt::makeLayout(268435456, layout) && layout.mediaBlocks == 268439552);
  assert(gpt::buildMetadata(layout, seed, *meta, sha256));
  const auto *m = meta->pmbr;
  assert(zeros(m, 446) && m[446] == 0 && m[450] == 0xee && le(m + 454, 4) == 1);
  assert(le(m + 458, 4) == 268439551 && zeros(m + 462, 48) && le(m + 510, 2) == 0xaa55);
  const uint8_t disk[] = {0xa1,0x67,0x24,0xd1,0x7c,0x58,0xd4,0x81,0xac,0x36,0xa7,0x7c,0xf8,0xb9,0x05,0x9c};
  const uint8_t part[] = {0x59,0x79,0xd7,0x41,0xce,0x09,0x80,0x8f,0xbc,0xe6,0x89,0xaf,0x99,0x11,0x65,0x35};
  const uint8_t apfs[] = {0xef,0x57,0x34,0x7c,0,0,0xaa,0x11,0xaa,0x11,0,0x30,0x65,0x43,0xec,0xac};
  auto *e = meta->entries;
  for (auto *h : {meta->primary, meta->backup}) {
    bool primary = h == meta->primary;
    assert(valid(h, e) && le(h + 8, 4) == 65536 && zeros(h + 20, 4) && zeros(h + 92, 420));
    assert(le(h + 24) == (primary ? 1 : 268439551) && le(h + 32) == (primary ? 268439551 : 1));
    assert(le(h + 40) == 2048 && le(h + 48) == 268437503 && !memcmp(h + 56, disk, 16));
    assert(le(h + 72) == (primary ? 2 : 268439519) && le(h + 88, 4) == 0x8800e937);
    assert(le(h + 16, 4) == (primary ? 0x408d6d22 : 0x92e0f0b1));
    h[32] ^= 1;
    assert(!valid(h, e));  // GPT-03
    h[32] ^= 1;
    e[16383] ^= 1;
    assert(!valid(h, e));  // GPT-04
    e[16383] ^= 1;
  }
  assert(!memcmp(e, apfs, 16) && !memcmp(e + 16, part, 16));
  assert(le(e + 32) == 2048 && le(e + 40) == 268437503 && !le(e + 48));
  assert(!memcmp(e + 56, "D\0a\0t\0a\0", 8) && zeros(e + 64, 16384 - 64));
  puts("PASS GPT-02..05: both headers, GUIDs, CRCs and independent corruption checks");

  uint64_t raw = UINT64_MAX;
  assert(gpt::mapPayload(layout, 2048, 1, raw) && raw == 0);
  assert(gpt::mapPayload(layout, 2056, 1, raw) && raw == 8);
  assert(gpt::mapPayload(layout, 268437503, 1, raw) && raw == 268435455);
  assert(gpt::containsPayload(layout, 2048, 268435456));
  assert(!gpt::containsPayload(layout, 2048, 0) && !gpt::containsPayload(layout, 2047, 2));
  assert(!gpt::containsPayload(layout, 268437503, 2) && !gpt::containsPayload(layout, UINT64_MAX, 2));
  gpt::VirtualGPTSegment seg;
  assert(!gpt::nextSegment(layout, *meta, 0, 0, seg));
  assert(!gpt::nextSegment(layout, *meta, 137441050623, 2, seg));
  assert(!gpt::nextSegment(layout, *meta, UINT64_MAX - 1, 3, seg));
  // Walk the entire disk in one request without materializing any payload.
  uint64_t cursor = 0, payload = 0, padding = 0;
  while (cursor < 137441050624) {
    assert(gpt::nextSegment(layout, *meta, cursor, 137441050624 - cursor, seg) && seg.length);
    if (!seg.data) {
      assert(cursor == 1048576 && seg.rawOffset == 0 && seg.length == 137438953472);
      payload += seg.length;
    } else if (cursor == 1024 || cursor == 268439519ULL * 512) {
      assert(seg.data == e && seg.length == 16384);
    } else if (cursor >= 34 * 512 && cursor < 268439519ULL * 512) {
      assert(zeros(seg.data, seg.length));
      padding += seg.length;
    }
    cursor += seg.length;
  }
  assert(cursor == 137441050624 && payload == 137438953472 && padding == (2014 + 2015) * 512);
  puts("PASS GPT-06, MAP-01..03, MAP-06: zero padding, inverse mapping and overflow");
}
