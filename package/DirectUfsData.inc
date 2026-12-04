// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by this board's build of ShengUfs, after the unchanged transport.
// Inclusive 4 KiB LBAs in the 100 GiB plan for this 256 GB OPD2404.
static constexpr uint64_t kPadBootFirst = 35091200;
static constexpr uint64_t kPadBootLast = 35353343;
static constexpr uint64_t kPadRootFirst = 35353344;
static constexpr uint64_t kPadRootLast = 39809791;
static constexpr uint64_t kPadDataFirst = 39809792;
static constexpr uint64_t kPadDataLast = 61305599;

IOReturn NativeUfsBlock::dataIo (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                IOStorageCompletion *completion)
{
  constexpr uint32_t sector = 4096;
  if (!buffer || !completion || !completion->action || !count || block >= bytes / sector ||
      count > bytes / sector - block || buffer->getLength () < count * sector) return kIOReturnBadArgument;
  if (!online) return kIOReturnNotReady;
  const IODirection direction = buffer->getDirection ();
  if (direction != kIODirectionIn && direction != kIODirectionOut) return kIOReturnBadArgument;

  // The board store path DMA maps only its boot-lifetime UFS slots.
  // This CPU-only buffer can return to the pool after an ambiguous completion.
  uint8_t *bounce = takeBounce ();
  uint64_t done = 0;
  IOReturn status = kIOReturnSuccess;
  while (done < count) {
    const uint64_t remaining = count - done;
    const uint32_t blocks = static_cast<uint32_t> (remaining < kDataMax / sector ? remaining : kDataMax / sector);
    const size_t length = blocks * sector;
    const uint64_t offset = done * sector;
    if (direction == kIODirectionOut) {
      if (buffer->readBytes (offset, bounce, length) != length ||
          !native_ufs_store_write (block + done, blocks, bounce)) {
        status = kIOReturnIOError;
        break;
      }
    } else if (!native_ufs_store_read (block + done, blocks, bounce) ||
               buffer->writeBytes (offset, bounce, length) != length) {
      status = kIOReturnIOError;
      break;
    }
    done += blocks;
  }
  giveBounce (bounce);
  completion->action (completion->target, completion->parameter, status, done * sector);
  return kIOReturnSuccess;
}

extern "C" bool native_ufs_pad_start_data (IOService *provider)
{
  constexpr uint64_t blocks = kPadDataLast - kPadDataFirst + 1;
  if (!gStoreGeometry.valid || gStoreGeometry.first != kPadRootFirst || gStoreGeometry.last != kPadRootLast ||
      gPadDataFirst != kPadDataFirst || gPadDataLast != kPadDataLast || storeMode () != 2 || gStoreRegionBlocks) return false;

  uint8_t *header = static_cast<uint8_t *> (IOMalloc (4096));
  if (!header) return false;
  const bool apfs = hostRead4k (0, kPadDataFirst, 1, header, UfsBufferMode::SlotOnly) == kIOReturnSuccess &&
                    memcmp (header + 32, "NXSB", 4) == 0 && le32 (header + 36) == 4096 && le64 (header + 40) == blocks;
  IOFree (header, 4096);
  if (!apfs) return false;

  NativeUfsBlock *disk = OSTypeAlloc (NativeUfsBlock);
  if (!disk) return false;
  if (!disk->init (static_cast<OSDictionary *> (nullptr)) ||
      !disk->configure ("OPD2404 Data", kPadDataFirst * 4096, blocks * 4096, true) || !disk->attach (provider)) {
    disk->release ();
    return false;
  }
  if (!hostStoreOpen (kPadDataFirst, blocks)) {
    disk->detach (provider);
    disk->release ();
    return false;
  }
  gStoreRegionFirst = kPadDataFirst;
  gStoreRegionBlocks = blocks;
  if (!disk->start (provider)) {
    gStoreRegionFirst = gStoreRegionBlocks = 0;
    gStoreOpen = false;
    gStoreFirst = gStoreBlocks = 0;
    disk->detach (provider);
    disk->release ();
    return false;
  }
  disk->release ();
  return true;
}

extern "C" int native_ufs_pad_volume (const char *uuid, dev_t *device, char *path, size_t size, uint64_t *bytes)
{
  if (!uuid || strlen (uuid) != 36 || !device || !path || size <= 6 || !bytes || !gStoreRegionBlocks) return 0;
  *device = NODEV;
  path[0] = 0;
  *bytes = 0;
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity (1);
  OSString *wanted = OSString::withCString (uuid);
  const bool ready = matching && properties && wanted && properties->setObject ("UUID", wanted) &&
                     matching->setObject ("IOPropertyMatch", properties);
  OSIterator *iterator = ready ? IOService::getMatchingServices (matching) : nullptr;
  OSSafeReleaseNULL (wanted);
  OSSafeReleaseNULL (properties);
  OSSafeReleaseNULL (matching);
  if (!iterator) return 0;

  IOService *media = OSDynamicCast (IOService, iterator->getNextObject ());
  if (!media || iterator->getNextObject ()) {
    iterator->release ();
    return 0;
  }
  OSString *name = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));
  OSNumber *majorNumber = OSDynamicCast (OSNumber, media->getProperty (kIOBSDMajorKey));
  OSNumber *minorNumber = OSDynamicCast (OSNumber, media->getProperty (kIOBSDMinorKey));
  if (name && name->getLength () && name->getLength () < size - 5 && majorNumber && minorNumber &&
      majorNumber->unsigned64BitValue () <= 255 && minorNumber->unsigned64BitValue () <= 0xffffff) {
    unsigned depth = 0;
    for (IOService *node = media; node && depth++ < 64; node = node->getProvider ()) {
      NativeUfsBlock *disk = OSDynamicCast (NativeUfsBlock, node);
      if (!disk) continue;
      if (disk->isDataPartition ()) {
        *device = static_cast<dev_t> (makedev (majorNumber->unsigned32BitValue (), minorNumber->unsigned32BitValue ()));
        snprintf (path, size, "/dev/%s", name->getCStringNoCopy ());
        *bytes = gStoreRegionBlocks * 4096;
      }
      break;
    }
  }
  iterator->release ();
  return *bytes != 0;
}
