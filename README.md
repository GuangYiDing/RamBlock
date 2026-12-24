# RamBlock

RAM-backed block device and sparse seed storage.

used for the RAM-backed Data volume and the optional persistent overlay.

The device reports a solid state medium (`Device Characteristics`, `Medium
Type`), which XNU reads through DKIOCISSOLIDSTATE for its I/O throttle periods,
read-ahead and page-in cluster sizes, and the swap thresholds when the swap
files live on it.

On macOS, packed Data disks larger than 2 GiB require a UFS store for writes.
They report `UFS` and `Internal` in `Protocol Characteristics` before registration,
so Disk Arbitration can identify the internal disk during APFS discovery.

Build and interface details: [documentation](https://unixnu.com/drivers/ram-block). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).

## Virtual GPT on macOS

Packed Data seeds larger than 2 GiB with a matching APFS superblock (NXSB,
4096-byte blocks, matching container size) present one Apple_APFS partition named
`Data` by default. The raw disk starts at LBA 2048 of this view. Each end
adds 1 MiB of read-only sectors, including the protective MBR, both GPT
copies and zero padding. A device write touching either end fails in full.
Partition I/O, the seed digest and the persistent window use the original
raw offsets and size. Boot with `ramblock-gpt=0` to expose the raw disk again.

The partition table is generated once in 17,920 bytes of RAM. The disk and
partition GUIDs are UUIDv8 values derived from the binary seed hash with
separate SHA-256 domains. No partition table is written to the store.
For a writable virtual GPT disk, the physical UFS GPT must pass checks
before and after the store window opens, before the overlay can write.
After opening the overlay, the driver checks the physical GPT again for
diagnostics, including after a reset writes the bitmap and header.

Kernels supplying all eight store hooks and `ml_static_mfree_prepare` can
use `-DRAMBLOCK_REQUIRE_PROVIDERS=1` for strong imports. Other builds keep
these hooks optional.

## Direct mode

With the persistent store open read-write, changed pages live only in the store
window (`PersistOverlay.h`) and the seed answers for the rest (`DirectDisk.h`).
Requests run concurrently: reads take no lock; a write holds its page range and
the flush lock shared and commits its bitmap bits under one lock; a flush holds
the flush lock exclusive, so every bit it writes names a page its first sync made
durable. The staging pool holds up to 16 buffers. Its first page
also serves as scratch for opening the overlay before direct I/O starts.

The store runs write back when the board offers cached writes, unless
`data-fua=1`: a synchronize, or the idle timer 5 s after a write, makes the
pages and then their bitmap blocks durable. A synchronize with no write since
the last flush sends no command.

`Test/concurrent.cpp` runs readers, writers, a flusher and power-loss snapshots
with the same lock structure in write-back and write-through modes; build it
with `-fsanitize=thread` as well. `Test/writeback.cpp` covers flush failures.

## Virtual GPT host tests

On macOS, `Test/virtual-gpt.cpp` checks independent GUID and CRC vectors.
`Test/virtual-gpt-io.cpp` runs the driver against IOKit stand-ins and a sparse
UFS window. It compares request traces and durable bytes across raw and
partitioned views, injects faults and races stop with in-flight requests.

```sh
for test in virtual-gpt virtual-gpt-io; do
  xcrun clang++ -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
    "Test/$test.cpp" -o "$test" && "./$test"
done
xcrun clang++ -std=c++17 -O1 -Wall -Wextra -Werror -DXNU_TARGET_OS_OSX=0 \
  -fsanitize=address,undefined Test/virtual-gpt-io.cpp -o raw-io && ./raw-io
xcrun clang++ -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=thread \
  Test/virtual-gpt-io.cpp -o gpt-thread && ./gpt-thread
```
