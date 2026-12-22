// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// A read-only GPT around a writable, unmodified APFS payload. All LBAs are in
// 512-byte sectors. The only shared state after publication is immutable.
#include "PersistOverlay.h"  // stateless little-endian helpers and CRC32

namespace gpt {
constexpr uint64_t kSector = 512, kPrefix = 2048, kSuffix = 2048;
constexpr uint32_t kEntryCount = 128, kEntryBytes = 128;
constexpr uint64_t kEntrySectors = kEntryCount * kEntryBytes / kSector;

struct VirtualGPTLayout {
  uint64_t rawBlocks, mediaBlocks;
};

struct VirtualGPTMetadata {
  uint8_t pmbr[kSector], primary[kSector], backup[kSector];
  uint8_t entries[kEntryCount * kEntryBytes];  // shared by the two copies
};
static_assert(sizeof(VirtualGPTMetadata) == 17920, "GPT metadata size");

inline bool makeLayout(uint64_t rawBlocks, VirtualGPTLayout &out) {
  if (!rawBlocks || rawBlocks % 8 || rawBlocks > UINT64_MAX / kSector - kPrefix - kSuffix) return false;
  out = {rawBlocks, rawBlocks + kPrefix + kSuffix};
  return true;
}

inline bool containsPayload(const VirtualGPTLayout &layout, uint64_t block, uint64_t count) {
  return block >= kPrefix && count && count <= layout.rawBlocks && block - kPrefix <= layout.rawBlocks - count;
}

inline bool mapPayload(const VirtualGPTLayout &layout, uint64_t block, uint64_t count, uint64_t &rawBlock) {
  if (!containsPayload(layout, block, count)) return false;
  rawBlock = block - kPrefix;
  return true;
}

// Hash the ASCII domain (no NUL) and the *binary* seed identity. Set the UUID
// bits in network order before reversing the first three fields for GPT.
template<class SHA256, size_t N>
inline void deriveGuid(const char (&domain)[N], const uint8_t seed[32], SHA256 &sha, uint8_t *guid) {
  uint8_t input[N - 1 + 32], hash[32];
  memcpy(input, domain, N - 1);
  memcpy(input + N - 1, seed, 32);
  sha(input, sizeof(input), hash);
  hash[6] = (hash[6] & 0x0f) | 0x80;
  hash[8] = (hash[8] & 0x3f) | 0x80;
  static const uint8_t order[] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
  for (unsigned i = 0; i < sizeof(order); ++i) guid[i] = hash[order[i]];
}

// The caller supplies a SHA-256 implementation and heap storage. Only the
// header and entry array CRCs cover these bytes, never the seed identity.
// Keep GUID scratch space out of the kernel start() frame.
template<class SHA256>
__attribute__((noinline))
bool buildMetadata(const VirtualGPTLayout &layout, const uint8_t seed[32], VirtualGPTMetadata &out, SHA256 sha) {
  VirtualGPTLayout checked;
  if (!seed || !makeLayout(layout.rawBlocks, checked) || checked.mediaBlocks != layout.mediaBlocks) return false;
  const uint64_t last = layout.mediaBlocks - 1, end = kPrefix + layout.rawBlocks - 1;
  memset(&out, 0, sizeof(out));
  uint8_t *entry = out.pmbr + 446;
  entry[2] = 2;  // starting CHS 0/0/2
  entry[4] = 0xee;
  entry[5] = entry[6] = entry[7] = 0xff;
  persist::put32(entry + 8, 1);
  persist::put32(entry + 12, last > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(last));
  out.pmbr[510] = 0x55;
  out.pmbr[511] = 0xaa;

  static const uint8_t apfs[] = {0xef,0x57,0x34,0x7c,0,0,0xaa,0x11,0xaa,0x11,0,0x30,0x65,0x43,0xec,0xac};
  static const uint8_t data[] = {'D',0,'a',0,'t',0,'a',0};
  memcpy(out.entries, apfs, sizeof(apfs));
  deriveGuid("RamBlock/GPT/part/v1", seed, sha, out.entries + 16);
  persist::put64(out.entries + 32, kPrefix);
  persist::put64(out.entries + 40, end);
  memcpy(out.entries + 56, data, sizeof(data));

  constexpr uint32_t headerBytes = 92;
  uint8_t *h = out.primary;
  memcpy(h, "EFI PART", 8);
  persist::put32(h + 8, 0x10000);
  persist::put32(h + 12, headerBytes);
  persist::put64(h + 24, 1);
  persist::put64(h + 32, last);
  persist::put64(h + 40, kPrefix);
  persist::put64(h + 48, end);
  deriveGuid("RamBlock/GPT/disk/v1", seed, sha, h + 56);
  persist::put64(h + 72, 2);
  persist::put32(h + 80, kEntryCount);
  persist::put32(h + 84, kEntryBytes);
  persist::put32(h + 88, persist::crc32(out.entries, sizeof(out.entries)));

  // Copy while both header CRC fields are still zero.
  memcpy(out.backup, h, headerBytes);
  persist::put64(out.backup + 24, last);
  persist::put64(out.backup + 32, 1);
  persist::put64(out.backup + 72, last - kEntrySectors);
  persist::put32(h + 16, persist::crc32(h, headerBytes));
  persist::put32(out.backup + 16, persist::crc32(out.backup, headerBytes));
  return true;
}

struct VirtualGPTSegment {
  const uint8_t *data;  // null for the payload, where rawOffset is valid
  uint64_t rawOffset, length;
};

// Byte cursor for a mixed read. Each step is bounded by the current region,
// the remaining request and (for padding) the static zero page.
inline bool nextSegment(const VirtualGPTLayout &layout, const VirtualGPTMetadata &meta,
                        uint64_t offset, uint64_t remaining, VirtualGPTSegment &out) {
  const uint64_t size = layout.mediaBlocks * kSector;
  if (!remaining || offset >= size || remaining > size - offset) return false;
  const uint64_t start = kPrefix * kSector, end = size - kSuffix * kSector;
  const uint64_t backup = size - kSector, entries = backup - sizeof(meta.entries);
  static const uint8_t zero[4096] = {};
  if (offset < kSector) {
    out = {meta.pmbr + offset, 0, kSector - offset};
  } else if (offset < 2 * kSector) {
    out = {meta.primary + (offset - kSector), 0, 2 * kSector - offset};
  } else if (offset < 2 * kSector + sizeof(meta.entries)) {
    out = {meta.entries + (offset - 2 * kSector), 0, 2 * kSector + sizeof(meta.entries) - offset};
  } else if (offset < start || (offset >= end && offset < entries)) {
    out = {zero, 0, (offset < start ? start : entries) - offset};
    if (out.length > sizeof(zero)) out.length = sizeof(zero);
  } else if (offset < end) {
    out = {nullptr, offset - start, end - offset};
  } else if (offset < backup) {
    out = {meta.entries + (offset - entries), 0, backup - offset};
  } else {
    out = {meta.backup + (offset - backup), 0, size - offset};
  }
  if (out.length > remaining) out.length = remaining;
  return true;
}
}  // namespace gpt
