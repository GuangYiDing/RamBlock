// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>

// APFS probes the seed before attachStore(). Only a large seed requires the UFS store for writes.
// Reporting Virtual Interface would classify Data as a disk image.
static void ramBlockPublishProtocol(IOService *device, bool isBig) {
  if (!isBig) return;
  OSDictionary *protocol = OSDictionary::withCapacity(2);
  if (!protocol) return;
  OSString *type = OSString::withCString("UFS");
  OSString *location = OSString::withCString(kIOPropertyInternalKey);
  if (type && location && protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, type) &&
      protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, location)) {
    device->setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
  }
  OSSafeReleaseNULL(location);
  OSSafeReleaseNULL(type);
  protocol->release();
}
